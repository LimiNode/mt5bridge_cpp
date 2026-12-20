/// \file dispatch/managed_trade_owner.cpp
/// \brief Implements the private managed-trade owner-loop bridge.

#include "managed_trade_owner.hpp"
#include "managed_ownership.hpp"
#include "managed_quantity.hpp"
#include "typed_managed_open_binding.hpp"

#include <mt5bridge/reconciliation/graph.hpp>
#include <mt5bridge/trade/deals.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>
#include <vector>

namespace mt5bridge::dispatch {
namespace {

enum class ManagedHistoryDealRole { entry, exit, inout, unknown };

/// \brief Classifies a broker history deal for managed settlement attribution.
ManagedHistoryDealRole classify_history_deal(std::uint32_t entry) {
    constexpr std::uint32_t kDealEntryIn = 0;
    constexpr std::uint32_t kDealEntryOut = 1;
    constexpr std::uint32_t kDealEntryInOut = 2;
    constexpr std::uint32_t kDealEntryOutBy = 3;
    switch (entry) {
    case kDealEntryIn:
        return ManagedHistoryDealRole::entry;
    case kDealEntryOut:
    case kDealEntryOutBy:
        return ManagedHistoryDealRole::exit;
    case kDealEntryInOut:
        return ManagedHistoryDealRole::inout;
    default:
        return ManagedHistoryDealRole::unknown;
    }
}

/// \brief Checks whether a classified deal belongs to the requested direction.
bool matches_history_deal_direction(ManagedHistoryDealRole role,
                                    bool entry_direction) {
    return (entry_direction && role == ManagedHistoryDealRole::entry) ||
           (!entry_direction && role == ManagedHistoryDealRole::exit);
}

bool is_result_pending(const OperationRecord &record) {
    return record.journal_state == JournalState::result_persisted ||
           record.journal_state == JournalState::reconciling;
}

/// \brief Rejects the factory-owned typed path at the legacy owner boundary.
bool is_typed_managed_open_record(const OperationRecord &record) {
    return record.request_encoding != RequestPayloadEncoding::opaque;
}

/// \brief A partial execution is terminal only after history accounts for the entire order.
/// \note Do not infer completion from an absent active order or a result retcode alone.
bool final_partial(const OperationRecord &record, const OperationReconciliationCycle &cycle,
                   std::uint64_t executed) {
    if (record.request_encoding == RequestPayloadEncoding::opaque ||
        !cycle.observation || !cycle.observation->refresh.sample)
        return false;
    const auto binding = decode_typed_managed_open_binding(record.request_payload);
    if (!binding || binding->quantity_domain != ManagedQuantityDomain::nanolots ||
        (binding->filling != 1 && binding->filling != 2) ||
        executed == 0 || executed >= binding->logical_volume ||
        record.reconciliation_bindings.size() != 2)
        return false;
    const auto &batch = cycle.observation->refresh.sample->batch();
    if (!observes(batch.observed_domains, ObservationDomain::active_orders) ||
        !observes(batch.observed_domains, ObservationDomain::history_orders))
        return false;
    const auto order_ticket = record.reconciliation_bindings.front().broker_ticket;
    for (const auto &active : batch.active_orders)
        if (active.ticket == order_ticket)
            return false;
    for (const auto &order : batch.history_orders) {
        if (order.ticket != order_ticket)
            continue;
        constexpr auto fields = MT5BRIDGE_ORDER_KNOWN_TICKET | MT5BRIDGE_ORDER_KNOWN_STATE |
            MT5BRIDGE_ORDER_KNOWN_VOLUME_INITIAL | MT5BRIDGE_ORDER_KNOWN_VOLUME_CURRENT |
            MT5BRIDGE_ORDER_KNOWN_TYPE | MT5BRIDGE_ORDER_KNOWN_SYMBOL |
            MT5BRIDGE_ORDER_KNOWN_TYPE_FILLING;
        if ((order.known_fields & fields) != fields || order.state != 2 ||
            order.type_filling != binding->filling || order.type != binding->side ||
            order.symbol != binding->symbol)
            return false;
        const auto initial = exact_observed_quantity(order.volume_initial, binding->broker_volume);
        const auto unfilled = exact_observed_quantity(order.volume_current, binding->broker_volume);
        return initial && initial->managed_logical_units() == binding->logical_volume &&
               unfilled && unfilled->managed_logical_units() == binding->logical_volume - executed;
    }
    return false;
}

} // namespace

bool ManagedTradeOwner::valid_managed_intent(const ManagedTradeIntent &intent) const {
    return account_.valid() && !intent.request_payload.empty() &&
           valid_managed_settlement_mode(intent.settlement_mode) &&
           intent.reconciliation_descriptor.valid() &&
           intent.reconciliation_descriptor.account == account_;
}

bool ManagedTradeOwner::valid_settled_record_shape(const OperationRecord &record) {
    if (!record.valid() || record.journal_state != JournalState::reconciling ||
        !record.reconciliation_descriptor ||
        record.reconciliation_descriptor->requested_volume == 0 ||
        record.settled_volume > record.reconciliation_descriptor->requested_volume)
        return false;

    // Allocation-gated CLOSE recovery is intentionally not admitted by the
    // legacy owner path. Stage C2 will supply the authoritative proof and
    // allocation-backed recovery boundary; there is no legacy fallback.
    if (record.operation_kind == OperationKind::close &&
        record.settlement_mode == ManagedSettlementMode::allocation_gated)
        return false;

    switch (record.operation_kind) {
    case OperationKind::open:
    case OperationKind::close:
        return record.settled_volume != 0 &&
               (record.operation_state == OperationState::partially_filled ||
                record.operation_state == OperationState::filled);
    case OperationKind::cancel:
        return record.settled_volume == 0 &&
               (record.operation_state == OperationState::reconciling ||
                record.operation_state == OperationState::cancelled);
    case OperationKind::unspecified:
        return false;
    }
    return false;
}

ManagedTradeOwner::ManagedTradeOwner(
    managed_trade::ManagedTradeState initial_state, AccountKey account,
    OperationJournal &journal, DispatchAdmissionBarrier &admission,
    runtime::OneShotDispatchBackend &backend,
    runtime::CurrentAccountProbe &account_probe, const SingleWriterLease &lease,
    runtime::DispatchTransport &transport)
    : state_(std::move(initial_state)), account_(std::move(account)), journal_(journal),
      admission_(admission), backend_(backend), account_probe_(account_probe),
      lease_(lease), transport_(transport),
      session_fencing_token_(lease_.held_fencing_token(account_).value_or(0)) {}

std::optional<managed_trade::ManagedTradeState>
ManagedTradeOwner::recover_settled_open(
    managed_trade::ManagedTradeState initial_state, const AccountKey &account,
    const JournalRecoveryResult &recovery) {
    if (!recovery.accepted() || !account.valid() || !initial_state.valid() ||
        initial_state.slice.operation_id != 0 || initial_state.plan.slice_count != 0 ||
        initial_state.open_volume != 0 || initial_state.pending_remainder_volume != 0 ||
        initial_state.slice.state != managed_trade::OperationState::idle)
        return std::nullopt;

    std::vector<const OperationRecord *> settled;
    for (const auto &record : recovery.records()) {
        if (record.key.account != account ||
            record.key.trade_id != initial_state.trade_id.value)
            continue;
        if (is_typed_managed_open_record(record))
            return std::nullopt;
        if (!record.valid() || record.journal_state != JournalState::reconciling ||
            record.operation_kind != OperationKind::open ||
            !record.reconciliation_descriptor ||
            record.reconciliation_descriptor->requested_volume == 0 ||
            record.settled_volume == 0 ||
            (record.operation_state != OperationState::partially_filled &&
             record.operation_state != OperationState::filled))
            return std::nullopt;
        settled.push_back(&record);
    }
    std::sort(settled.begin(), settled.end(),
              [](const auto *left, const auto *right) {
                  return left->key.operation_id < right->key.operation_id;
              });

    auto candidate = std::move(initial_state);
    for (const auto *record : settled) {
        const auto requested = record->reconciliation_descriptor->requested_volume;
        if (candidate.slice.operation_id == (std::numeric_limits<std::uint64_t>::max)() ||
            record->key.operation_id != candidate.slice.operation_id + 1 ||
            requested == 0 || requested > candidate.plan.max_slice_volume ||
            record->settled_volume > requested)
            return std::nullopt;
        const auto expected_state =
            record->settled_volume == requested
                ? OperationState::filled
                : OperationState::partially_filled;
        if (record->operation_state != expected_state ||
            candidate.start_open_slice(requested) !=
                managed_trade::MutationStatus::applied ||
            candidate.enter_submitting() !=
                managed_trade::MutationStatus::applied ||
            candidate.record_fill(record->settled_volume) !=
                managed_trade::MutationStatus::applied ||
            candidate.reconcile() != managed_trade::MutationStatus::applied ||
            candidate.slice.operation_id != record->key.operation_id ||
            !candidate.valid())
            return std::nullopt;
    }
    return candidate;
}

std::optional<managed_trade::ManagedTradeState>
ManagedTradeOwner::recover_settled_trade(
    managed_trade::ManagedTradeState initial_state, const AccountKey &account,
    const JournalRecoveryResult &recovery) {
    if (!recovery.accepted() || !account.valid() || !initial_state.valid() ||
        initial_state.slice.operation_id != 0 || initial_state.plan.slice_count != 0 ||
        initial_state.open_volume != 0 || initial_state.pending_remainder_volume != 0 ||
        initial_state.slice.state != managed_trade::OperationState::idle)
        return std::nullopt;

    std::vector<const OperationRecord *> records;
    for (const auto &record : recovery.records()) {
        if (record.key.account != account ||
            record.key.trade_id != initial_state.trade_id.value)
            continue;
        if (is_typed_managed_open_record(record))
            return std::nullopt;
        if (!valid_settled_record_shape(record))
            return std::nullopt;
        records.push_back(&record);
    }
    std::sort(records.begin(), records.end(),
              [](const auto *left, const auto *right) {
                  return left->key.operation_id < right->key.operation_id;
              });

    for (const auto *record : records) {
        if (!replay_settlement(initial_state, *record))
            return std::nullopt;
    }
    return initial_state;
}

bool ManagedTradeOwner::replay_settlement(
    managed_trade::ManagedTradeState &candidate, const OperationRecord &record) {
    if (!valid_settled_record_shape(record))
        return false;
    if (candidate.slice.operation_id ==
            (std::numeric_limits<std::uint64_t>::max)() ||
        record.key.operation_id != candidate.slice.operation_id + 1)
        return false;

    const auto requested = record.reconciliation_descriptor->requested_volume;
    managed_trade::MutationStatus status = managed_trade::MutationStatus::invalid_state;
    switch (record.operation_kind) {
    case OperationKind::open:
        if (requested == 0 || requested > candidate.plan.max_slice_volume ||
            record.settled_volume > requested ||
            record.operation_state !=
                (record.settled_volume == requested ? OperationState::filled
                                                      : OperationState::partially_filled) ||
            candidate.start_open_slice(requested) !=
                managed_trade::MutationStatus::applied ||
            candidate.enter_submitting() != managed_trade::MutationStatus::applied ||
            candidate.record_fill(record.settled_volume) !=
                managed_trade::MutationStatus::applied)
            return false;
        status = candidate.reconcile();
        break;
    case OperationKind::close:
        if (requested == 0 || requested > candidate.open_volume ||
            record.settled_volume > requested ||
            record.operation_state !=
                (record.settled_volume == requested ? OperationState::filled
                                                      : OperationState::partially_filled) ||
            (!candidate.close_obligation.requested &&
             candidate.request_close() != managed_trade::MutationStatus::applied) ||
            candidate.start_close(requested) !=
                managed_trade::MutationStatus::applied ||
            candidate.enter_submitting() != managed_trade::MutationStatus::applied ||
            candidate.record_fill(record.settled_volume) !=
                managed_trade::MutationStatus::applied)
            return false;
        status = candidate.reconcile();
        break;
    case OperationKind::cancel:
        {
            if (candidate.restore_cancel_reconciliation(
                    record.key.operation_id, requested) !=
                managed_trade::MutationStatus::applied) {
                return false;
            }
            if (record.operation_state == OperationState::cancelled) {
                if (candidate.record_cancel_accepted() !=
                        managed_trade::MutationStatus::applied ||
                    candidate.reconcile() !=
                        managed_trade::MutationStatus::applied)
                    return false;
            }
            status = managed_trade::MutationStatus::applied;
            break;
        }
    case OperationKind::unspecified:
        return false;
    }
    if (status != managed_trade::MutationStatus::applied ||
        candidate.slice.operation_id != record.key.operation_id ||
        !candidate.valid())
        return false;
    candidate.slice.remainder_final = record.remainder_final;
    if (record.remainder_final && record.operation_kind == OperationKind::open)
        candidate.pending_remainder_volume = 0;
    return candidate.valid();
}

std::optional<managed_trade::ManagedTradeState>
ManagedTradeOwner::recover_pending_open(
    managed_trade::ManagedTradeState initial_state, const AccountKey &account,
    const JournalRecoveryResult &recovery) {
    if (!recovery.accepted() || !account.valid() || !initial_state.valid() ||
        initial_state.slice.operation_id != 0 || initial_state.plan.slice_count != 0 ||
        initial_state.open_volume != 0 || initial_state.pending_remainder_volume != 0 ||
        initial_state.slice.state != managed_trade::OperationState::idle)
        return std::nullopt;

    std::vector<const OperationRecord *> records;
    for (const auto &record : recovery.records()) {
        if (record.key.account != account ||
            record.key.trade_id != initial_state.trade_id.value)
            continue;
        if (is_typed_managed_open_record(record))
            return std::nullopt;
        records.push_back(&record);
    }
    std::sort(records.begin(), records.end(),
              [](const auto *left, const auto *right) {
                  return left->key.operation_id < right->key.operation_id;
              });

    auto candidate = std::move(initial_state);
    bool pending_found = false;
    for (const auto *record : records) {
        if (!record->valid() || record->operation_kind != OperationKind::open ||
            !record->reconciliation_descriptor ||
            record->reconciliation_descriptor->requested_volume == 0 ||
            record->reconciliation_descriptor->requested_volume >
                candidate.plan.max_slice_volume ||
            record->settlement_mode != ManagedSettlementMode::legacy ||
            candidate.slice.operation_id ==
                (std::numeric_limits<std::uint64_t>::max)() ||
            record->key.operation_id != candidate.slice.operation_id + 1)
            return std::nullopt;

        const auto requested = record->reconciliation_descriptor->requested_volume;
        if (!pending_found && record->journal_state == JournalState::reconciling &&
            record->settled_volume != 0 &&
            record->settled_volume <= requested &&
            (record->operation_state == OperationState::partially_filled ||
             record->operation_state == OperationState::filled)) {
            const auto expected_state =
                record->settled_volume == requested ? OperationState::filled
                                                    : OperationState::partially_filled;
            if (record->operation_state != expected_state ||
                candidate.start_open_slice(requested) !=
                    managed_trade::MutationStatus::applied ||
                candidate.enter_submitting() !=
                    managed_trade::MutationStatus::applied ||
                candidate.record_fill(record->settled_volume) !=
                    managed_trade::MutationStatus::applied ||
                candidate.reconcile() != managed_trade::MutationStatus::applied)
                return std::nullopt;
            continue;
        }

        if (pending_found || !journal_at_least_dispatching(record->journal_state) ||
            record->settled_volume != 0 ||
            (record->operation_state != OperationState::submitting &&
             record->operation_state != OperationState::accepted &&
             record->operation_state != OperationState::reconciling))
            return std::nullopt;

        if (candidate.start_open_slice(requested) !=
                managed_trade::MutationStatus::applied ||
            candidate.enter_submitting() != managed_trade::MutationStatus::applied ||
            candidate.slice.operation_id != record->key.operation_id)
            return std::nullopt;
        pending_found = true;
    }

    return pending_found ? std::optional<managed_trade::ManagedTradeState>(
                               std::move(candidate))
                         : std::nullopt;
}

std::optional<OperationKey> ManagedTradeOwner::current_key() const {
    if (!state_.trade_id.valid() || state_.slice.operation_id == 0 ||
        !account_.valid())
        return std::nullopt;
    return OperationKey{account_, state_.trade_id.value, state_.slice.operation_id};
}

OwnerStepResult ManagedTradeOwner::result_for(
    OwnerStepStatus status, std::optional<OperationKey> key,
    std::optional<OperationRecord> record) const {
    OwnerStepResult result;
    result.status = status;
    result.key = std::move(key);
    result.record = std::move(record);
    return result;
}

std::optional<OperationRecord> ManagedTradeOwner::current_open_record_for_cancel() const {
    if (!account_.valid() || !state_.trade_id.valid() ||
        (state_.slice.kind != managed_trade::OperationKind::cancel &&
         state_.pending_remainder_volume == 0))
        return std::nullopt;
    std::uint64_t open_operation_id = state_.slice.operation_id;
    if (state_.slice.kind == managed_trade::OperationKind::cancel) {
        if (open_operation_id == 0)
            return std::nullopt;
        --open_operation_id;
    } else if (state_.slice.kind != managed_trade::OperationKind::open ||
               state_.slice.state != managed_trade::OperationState::partially_filled) {
        return std::nullopt;
    }
    const auto record = journal_.find(
        OperationKey{account_, state_.trade_id.value, open_operation_id});
    if (!record || (record->operation_kind != OperationKind::open &&
                    !(state_.slice.kind == managed_trade::OperationKind::cancel &&
                      record->request_encoding == RequestPayloadEncoding::typed_managed_close)) ||
        record->journal_state != JournalState::reconciling ||
        (record->operation_state != OperationState::partially_filled &&
         record->operation_state != OperationState::filled) ||
        record->settled_volume == 0 || !record->reconciliation_descriptor)
        return std::nullopt;
    return record;
}

bool ManagedTradeOwner::cancel_descriptor_matches_open(
    const ReconciliationDescriptor &descriptor,
    const OperationRecord &open_record) const {
    if (!descriptor.valid() || descriptor.settled_state != OperationState::cancelled ||
        !open_record.reconciliation_descriptor)
        return false;

    const auto bound_ticket = [](const OperationRecord &record,
                                 ReconciliationPredicateKind kind) {
        for (const auto &predicate : record.reconciliation_descriptor->predicates) {
            if (predicate.kind != kind)
                continue;
            if (predicate.ticket != 0)
                return predicate.ticket;
            if (predicate.correlation_id == 0)
                return std::uint64_t{0};
            for (const auto &binding : record.reconciliation_bindings) {
                if (binding.correlation_id == predicate.correlation_id)
                    return binding.broker_ticket;
            }
            return std::uint64_t{0};
        }
        return std::uint64_t{0};
    };

    const auto order_ticket = bound_ticket(
        open_record, ReconciliationPredicateKind::active_order_present);
    if (order_ticket == 0)
        return false;

    const ReconciliationPredicate *absence = nullptr;
    for (const auto &predicate : descriptor.predicates) {
        if (predicate.kind == ReconciliationPredicateKind::active_order_absent) {
            if (absence)
                return false;
            absence = &predicate;
        } else {
            return false;
        }
    }
    return absence && absence->ticket == order_ticket;
}

std::optional<managed_trade::Volume>
ManagedTradeOwner::cancel_cumulative_entry_volume(
    const OperationReconciliationCycle &cycle,
    const OperationReconciliationWorker &worker,
    const OperationRecord &open_record) const {
    if (!cycle.observation || !cycle.observation->refresh.sample ||
        !open_record.reconciliation_descriptor)
        return std::nullopt;
    const auto &sample = *cycle.observation->refresh.sample;
    if (!observes(sample.batch().observed_domains, ObservationDomain::history_deals) ||
        !sample.batch().history_deals_window)
        return std::nullopt;
    const auto &baseline = worker.effective_baseline();
    if (!baseline || !baseline->valid() ||
        worker.graph().domain_revision(ObservationDomain::history_deals) <=
            baseline->history_deals_revision())
        return std::nullopt;

    std::uint64_t anchor_ticket = 0;
    std::optional<ObservationWindow> requested_window;
    for (const auto &predicate : open_record.reconciliation_descriptor->predicates) {
        if (predicate.kind != ReconciliationPredicateKind::history_deal_present)
            continue;
        if (anchor_ticket != 0 || !predicate.history_window)
            return std::nullopt;
        anchor_ticket = predicate.ticket;
        if (anchor_ticket == 0 && predicate.correlation_id != 0) {
            for (const auto &binding : open_record.reconciliation_bindings) {
                if (binding.correlation_id == predicate.correlation_id) {
                    anchor_ticket = binding.broker_ticket;
                    break;
                }
            }
        }
        requested_window = predicate.history_window;
    }
    if (anchor_ticket == 0 || !requested_window ||
        sample.batch().history_deals_window->from_msc > requested_window->from_msc ||
        sample.batch().history_deals_window->to_msc < requested_window->to_msc ||
        !worker.graph().history_deals_covered(
            *requested_window, baseline->history_deals_revision()))
        return std::nullopt;

    constexpr std::uint64_t kRequiredDealFields =
        MT5BRIDGE_DEAL_KNOWN_TICKET | MT5BRIDGE_DEAL_KNOWN_ORDER_TICKET |
        MT5BRIDGE_DEAL_KNOWN_POSITION_ID | MT5BRIDGE_DEAL_KNOWN_ENTRY |
        MT5BRIDGE_DEAL_KNOWN_VOLUME | MT5BRIDGE_DEAL_KNOWN_TIME;
    const auto deals = worker.graph().history_deals();
    const auto anchor = std::find_if(
        deals.begin(), deals.end(), [anchor_ticket](const Mt5DealSnapshot &deal) {
            return deal.ticket == anchor_ticket;
        });
    if (anchor == deals.end() ||
        (anchor->known_fields & kRequiredDealFields) != kRequiredDealFields ||
        anchor->order_ticket == 0 || anchor->position_id == 0 ||
        anchor->time_msc < requested_window->from_msc ||
        anchor->time_msc > requested_window->to_msc ||
        (anchor->entry != 0 && anchor->entry != 2))
        return std::nullopt;

    long double total = 0.0L;
    bool attributed_entry = false;
    for (const auto &deal : deals) {
        if (deal.order_ticket != anchor->order_ticket ||
            deal.position_id != anchor->position_id ||
            deal.time_msc < requested_window->from_msc ||
            deal.time_msc > requested_window->to_msc)
            continue;
        if ((deal.known_fields & kRequiredDealFields) != kRequiredDealFields ||
            (deal.entry != 0 && deal.entry != 2) || !std::isfinite(deal.volume) ||
            deal.volume <= 0.0)
            return std::nullopt;
        total += static_cast<long double>(deal.volume);
        if (!std::isfinite(total))
            return std::nullopt;
        attributed_entry = true;
    }
    if (!attributed_entry || total <= 0.0L || std::floor(total) != total ||
        total > static_cast<long double>((std::numeric_limits<managed_trade::Volume>::max)()))
        return std::nullopt;
    return static_cast<managed_trade::Volume>(total);
}

OwnerStepResult ManagedTradeOwner::prepare_durable_operation(
    managed_trade::ManagedTradeState candidate, OperationKind kind,
    ManagedTradeIntent intent) {
    intent.reconciliation_descriptor.requested_volume =
        candidate.slice.requested_volume;
    if (is_typed_managed_open_payload(intent.request_payload) ||
        !candidate.valid() || !valid_managed_intent(intent) ||
        (kind == OperationKind::open &&
         candidate.slice.kind != managed_trade::OperationKind::open) ||
        (kind == OperationKind::close &&
         candidate.slice.kind != managed_trade::OperationKind::close) ||
        (kind == OperationKind::cancel &&
         candidate.slice.kind != managed_trade::OperationKind::cancel) ||
        ((kind == OperationKind::open || kind == OperationKind::close) &&
         intent.reconciliation_descriptor.settled_state != OperationState::filled &&
         intent.reconciliation_descriptor.settled_state !=
             OperationState::partially_filled) ||
        (kind == OperationKind::cancel &&
         intent.reconciliation_descriptor.settled_state != OperationState::cancelled))
        return result_for(OwnerStepStatus::invalid_request);

    // C2 currently validates only a structural INOUT candidate. Until an
    // independent managed-attribution source exists, production owner
    // preparation must not create a gated record.
    if (intent.settlement_mode == ManagedSettlementMode::allocation_gated)
        return result_for(OwnerStepStatus::invalid_request);

    const OperationKey key{account_, candidate.trade_id.value,
                           candidate.slice.operation_id};
    if (journal_.find(key))
        return result_for(OwnerStepStatus::invalid_state, key, journal_.find(key));

    const auto created = journal_.create(
        key, std::move(intent.request_payload), kind, intent.settlement_mode);
    if (!created.accepted())
        return result_for(OwnerStepStatus::durable_failure, key, created.record);
    return finish_preparation(std::move(candidate), std::move(intent.reconciliation_descriptor));
}

OwnerStepResult ManagedTradeOwner::finish_preparation(
    managed_trade::ManagedTradeState candidate, ReconciliationDescriptor contract) {
    const OperationKey key{account_, candidate.trade_id.value, candidate.slice.operation_id};
    const auto prechecking = journal_.transition_operation(
        key, OperationState::prechecking);
    if (!prechecking.accepted())
        return result_for(OwnerStepStatus::durable_failure, key, prechecking.record);
    const auto prechecked = journal_.transition_journal(key, JournalState::prechecked);
    if (!prechecked.accepted())
        return result_for(OwnerStepStatus::durable_failure, key, prechecked.record);
    const auto intent_persisted = journal_.transition_journal(
        key, JournalState::dispatch_intent_persisted);
    if (!intent_persisted.accepted())
        return result_for(OwnerStepStatus::durable_failure, key,
                          intent_persisted.record);
    const auto descriptor = journal_.persist_reconciliation_descriptor(
        key, std::move(contract));
    if (!descriptor.accepted())
        return result_for(OwnerStepStatus::durable_failure, key, descriptor.record);
    state_ = std::move(candidate);
    return result_for(OwnerStepStatus::prepared, key, descriptor.record);
}

OwnerStepResult ManagedTradeOwner::prepare_open(managed_trade::Volume volume,
                                                ManagedTradeIntent intent) {
    if (!state_.valid() || !valid_managed_intent(intent))
        return result_for(OwnerStepStatus::invalid_request);
    auto candidate = state_;
    if (candidate.start_open_slice(volume) != managed_trade::MutationStatus::applied)
        return result_for(OwnerStepStatus::invalid_state);
    return prepare_durable_operation(std::move(candidate), OperationKind::open,
                                     std::move(intent));
}

bool ManagedTradeOwner::start_close(managed_trade::ManagedTradeState &state,
                                     managed_trade::Volume volume) {
    return (state.close_obligation.requested ||
            state.request_close() == managed_trade::MutationStatus::applied) &&
           state.start_close(volume) == managed_trade::MutationStatus::applied;
}

OwnerStepResult ManagedTradeOwner::prepare_close(managed_trade::Volume volume,
                                                 ManagedTradeIntent intent) {
    if (!state_.valid() || !valid_managed_intent(intent))
        return result_for(OwnerStepStatus::invalid_request);
    auto candidate = state_;
    if (!start_close(candidate, volume))
        return result_for(OwnerStepStatus::invalid_state);
    return prepare_durable_operation(std::move(candidate), OperationKind::close,
                                     std::move(intent));
}

OwnerStepResult ManagedTradeOwner::prepare_cancel(ManagedTradeIntent intent) {
    if (!state_.valid() || !valid_managed_intent(intent))
        return result_for(OwnerStepStatus::invalid_request);
    const auto open_record = current_open_record_for_cancel();
    if (!open_record ||
        !cancel_descriptor_matches_open(intent.reconciliation_descriptor, *open_record))
        return result_for(OwnerStepStatus::invalid_state);
    auto candidate = state_;
    if (candidate.start_cancel() != managed_trade::MutationStatus::applied)
        return result_for(OwnerStepStatus::invalid_state);
    return prepare_durable_operation(std::move(candidate), OperationKind::cancel,
                                     std::move(intent));
}

OwnerStepResult ManagedTradeOwner::execute_pending(
    const DispatchAdmissionRequest &request) {
    const auto key = current_key();
    const auto pending = key ? journal_.find(*key) : std::nullopt;
    if (pending && (pending->request_encoding != RequestPayloadEncoding::opaque ||
                    is_typed_managed_open_payload(pending->request_payload)))
        return result_for(OwnerStepStatus::invalid_request, key, pending);
    return dispatch_prepared(request);
}

OwnerStepResult ManagedTradeOwner::dispatch_prepared(
    const DispatchAdmissionRequest &request) {
    if (!state_.valid())
        return result_for(OwnerStepStatus::invalid_request);
    if (state_.slice.state != managed_trade::OperationState::dispatching)
        return result_for(OwnerStepStatus::invalid_state, current_key());
    const auto key = current_key();
    if (!key)
        return result_for(OwnerStepStatus::invalid_request);
    if (!journal_.find(*key))
        return result_for(OwnerStepStatus::invalid_request, key);
    if (!lease_held()) {
        auto result = result_for(OwnerStepStatus::admission_rejected, key,
                                 journal_.find(*key));
        result.admission_status = DispatchAdmissionStatus::lease_not_held;
        return result;
    }
    auto admitted = admission_.admit(*key, request, lease_);
    if (!admitted.admitted()) {
        auto result = result_for(OwnerStepStatus::admission_rejected, key,
                                journal_.find(*key));
        result.admission_status = admitted.status;
        return result;
    }

    auto executed = backend_.execute(journal_, *key, std::move(*admitted.permit),
                                      account_probe_, lease_, transport_);
    auto record = executed.record ? executed.record : journal_.find(*key);
    auto result = result_for(OwnerStepStatus::execution_failed, key, record);
    result.execution_status = executed.status;
    result.retcode = executed.retcode;

    if (executed.status == runtime::OneShotExecutionStatus::completed && record) {
        if (record->operation_state == OperationState::rejected) {
            auto candidate = state_;
            if (!state_to_submitting(&candidate) ||
                candidate.record_rejected() != managed_trade::MutationStatus::applied ||
                candidate.reconcile() != managed_trade::MutationStatus::applied)
                return result;
            state_ = std::move(candidate);
            result.status = OwnerStepStatus::completed;
            return result;
        }
        if (record->operation_state == OperationState::accepted ||
            record->operation_state == OperationState::reconciling) {
            auto candidate = state_;
            if (!state_to_submitting(&candidate))
                return result;
            state_ = std::move(candidate);
            result.status = OwnerStepStatus::awaiting_reconciliation;
            return result;
        }
    }

    const bool barrier_reached = record &&
                                 record->journal_state == JournalState::dispatching &&
                                 record->operation_state == OperationState::submitting;
    const bool result_needs_reconciliation =
        record && is_result_pending(*record) && !record->result_payload.empty();
    const bool uncertain_after_barrier =
        barrier_reached || executed.status == runtime::OneShotExecutionStatus::transport_failure ||
        executed.status == runtime::OneShotExecutionStatus::result_not_durable ||
        executed.status == runtime::OneShotExecutionStatus::reconciliation_binding_failed ||
        (executed.status == runtime::OneShotExecutionStatus::account_mismatch &&
         record && record->operation_state == OperationState::submitting) ||
        (executed.status == runtime::OneShotExecutionStatus::lease_lost && barrier_reached);

    if (result_needs_reconciliation &&
        executed.status == runtime::OneShotExecutionStatus::lifecycle_transition_failed) {
        auto candidate = state_;
        if (!state_to_submitting(&candidate))
            return result;
        state_ = std::move(candidate);
        result.status = OwnerStepStatus::awaiting_reconciliation;
        return result;
    }

    if (uncertain_after_barrier) {
        if (!mark_journal_reconciling(*key)) {
            result.status = OwnerStepStatus::durable_failure;
            result.record = journal_.find(*key);
            return result;
        }
        auto candidate = state_;
        if (!state_to_submitting(&candidate))
            return result;
        state_ = std::move(candidate);
        result.status = OwnerStepStatus::ambiguous;
        result.record = journal_.find(*key);
    }
    return result;
}

OwnerStepResult ManagedTradeOwner::settle_reconciliation(
    OperationReconciliationWorker &worker, bool trade_event_gap,
    bool deadline_expired) {
    if (!state_.valid())
        return result_for(OwnerStepStatus::invalid_request);
    if (state_.slice.state != managed_trade::OperationState::submitting)
        return result_for(OwnerStepStatus::invalid_state, current_key());
    if (state_.slice.kind != managed_trade::OperationKind::open)
        return result_for(OwnerStepStatus::invalid_state, current_key());

    const auto key = current_key();
    if (!key)
        return result_for(OwnerStepStatus::invalid_request);
    if (worker.key() != *key)
        return result_for(OwnerStepStatus::invalid_request, key,
                          journal_.find(*key));
    const auto current = journal_.find(*key);
    if (!current || !current->reconciliation_descriptor)
        return result_for(OwnerStepStatus::invalid_state, key, current);
    const auto settled_state = current->reconciliation_descriptor->settled_state;
    if (settled_state != OperationState::filled &&
        settled_state != OperationState::partially_filled)
        return result_for(OwnerStepStatus::invalid_state, key, current);

    const auto cycle = worker.step(trade_event_gap, deadline_expired);
    auto result = result_for(OwnerStepStatus::durable_failure, key, cycle.record);
    if (!result.record)
        result.record = journal_.find(*key);

    switch (cycle.status) {
    case OperationReconciliationStatus::pending:
    case OperationReconciliationStatus::not_observed:
    case OperationReconciliationStatus::trade_event_gap:
        result.status = OwnerStepStatus::awaiting_reconciliation;
        return result;
    case OperationReconciliationStatus::account_mismatch:
    case OperationReconciliationStatus::ambiguous:
        if (!cycle.record ||
            !has_observation_provenance(cycle, worker, *key, *cycle.record)) {
            result.status = OwnerStepStatus::ambiguous;
            return result;
        }
        if (cycle.record->operation_state != OperationState::ambiguous)
            return result;
        {
            auto candidate = state_;
            if (candidate.record_unknown() != managed_trade::MutationStatus::applied ||
                candidate.reconcile() != managed_trade::MutationStatus::applied)
                return result;
            state_ = std::move(candidate);
        }
        result.status = OwnerStepStatus::ambiguous;
        return result;
    case OperationReconciliationStatus::invalid_request:
        result.status = OwnerStepStatus::invalid_request;
        return result;
    case OperationReconciliationStatus::operation_not_found:
    case OperationReconciliationStatus::invalid_state:
        result.status = OwnerStepStatus::invalid_state;
        return result;
    case OperationReconciliationStatus::persistence_failed:
        return result;
    case OperationReconciliationStatus::confirmed:
        if (!cycle.record ||
            cycle.record->operation_state != OperationState::reconciling ||
            !has_observation_provenance(cycle, worker, *key, *cycle.record))
            break;
        {
            const auto executed = history_deal_volume(
                cycle, worker, *cycle.record, DealDirection::entry);
            if (!executed || *executed == 0 || state_.slice.requested_volume == 0)
                break;

            if (*executed > state_.slice.requested_volume)
                break;
            const auto applied_volume = *executed;
            const auto target_state =
                *executed == state_.slice.requested_volume
                    ? OperationState::filled
                    : OperationState::partially_filled;
            auto candidate = state_;
            if (candidate.record_fill(applied_volume) !=
                    managed_trade::MutationStatus::applied ||
                candidate.reconcile() != managed_trade::MutationStatus::applied)
                break;
            if (!publish_open(*cycle.record, worker.graph(), *executed))
                return result;
            const auto final = final_partial(*cycle.record, cycle, *executed);
            candidate.slice.remainder_final = final;
            if (final)
                candidate.pending_remainder_volume = 0;
            const auto transitioned =
                fenced_settlement_transition(*key, target_state, *executed, final);
            if (!transitioned || !transitioned->accepted())
                break;
            state_ = std::move(candidate);
            result.record = transitioned->record;
            result.status = target_state == OperationState::filled
                                 ? OwnerStepStatus::completed
                                 : OwnerStepStatus::partially_filled;
            return result;
        }
        result.status = OwnerStepStatus::awaiting_reconciliation;
        return result;
    }

    if (cycle.status == OperationReconciliationStatus::confirmed)
        result.status = OwnerStepStatus::awaiting_reconciliation;
    return result;
}

OwnerStepResult ManagedTradeOwner::settle_pending_remainder(
    OperationReconciliationWorker &worker, bool trade_event_gap,
    bool deadline_expired) {
    if (!state_.valid())
        return result_for(OwnerStepStatus::invalid_request);
    if (state_.slice.kind != managed_trade::OperationKind::open ||
        state_.slice.state != managed_trade::OperationState::partially_filled ||
        state_.pending_remainder_volume == 0)
        return result_for(OwnerStepStatus::invalid_state, current_key());

    const auto key = current_key();
    if (!key)
        return result_for(OwnerStepStatus::invalid_request);
    if (worker.key() != *key)
        return result_for(OwnerStepStatus::invalid_request, key,
                          journal_.find(*key));
    const auto current = journal_.find(*key);
    if (!current || current->journal_state != JournalState::reconciling ||
        current->operation_state != OperationState::partially_filled ||
        !current->reconciliation_descriptor)
        return result_for(OwnerStepStatus::invalid_state, key, current);

    const auto cycle = worker.step(trade_event_gap, deadline_expired);
    auto result = result_for(OwnerStepStatus::durable_failure, key, cycle.record);
    if (!result.record)
        result.record = journal_.find(*key);

    switch (cycle.status) {
    case OperationReconciliationStatus::pending:
    case OperationReconciliationStatus::not_observed:
    case OperationReconciliationStatus::trade_event_gap:
        result.status = OwnerStepStatus::awaiting_reconciliation;
        return result;
    case OperationReconciliationStatus::account_mismatch:
    case OperationReconciliationStatus::ambiguous:
        result.status = OwnerStepStatus::ambiguous;
        return result;
    case OperationReconciliationStatus::invalid_request:
        result.status = OwnerStepStatus::invalid_request;
        return result;
    case OperationReconciliationStatus::operation_not_found:
    case OperationReconciliationStatus::invalid_state:
        result.status = OwnerStepStatus::invalid_state;
        return result;
    case OperationReconciliationStatus::persistence_failed:
        return result;
    case OperationReconciliationStatus::confirmed:
        if (!cycle.record ||
            !has_observation_provenance(cycle, worker, *key, *cycle.record) ||
            cycle.record->settled_volume != state_.slice.result_volume)
            break;
        {
            const auto cumulative = history_deal_volume(
                cycle, worker, *cycle.record, DealDirection::entry);
            if (!cumulative || *cumulative == 0 ||
                *cumulative < cycle.record->settled_volume ||
                *cumulative > state_.slice.requested_volume)
                break;

            const auto delta = *cumulative - cycle.record->settled_volume;
            const auto final = final_partial(*cycle.record, cycle, *cumulative);
            if ((!delta && !final) || delta > state_.pending_remainder_volume)
                break;
            auto candidate = state_;
            if (delta && candidate.observe_pending_remainder(delta) !=
                managed_trade::MutationStatus::applied)
                break;
            candidate.slice.remainder_final = final;
            if (final)
                candidate.pending_remainder_volume = 0;
            const auto target_state = candidate.slice.state ==
                                              managed_trade::OperationState::filled
                                          ? OperationState::filled
                                          : OperationState::partially_filled;
            if (!publish_open(*cycle.record, worker.graph(), *cumulative))
                return result;
            const auto transitioned =
                fenced_settlement_transition(*key, target_state, *cumulative, final);
            if (!transitioned || !transitioned->accepted())
                break;
            state_ = std::move(candidate);
            result.record = transitioned->record;
            result.status = target_state == OperationState::filled
                                ? OwnerStepStatus::completed
                                : OwnerStepStatus::partially_filled;
            return result;
        }
        result.status = OwnerStepStatus::awaiting_reconciliation;
        return result;
    }

    if (cycle.status == OperationReconciliationStatus::confirmed)
        result.status = OwnerStepStatus::awaiting_reconciliation;
    return result;
}

OwnerStepResult ManagedTradeOwner::settle_close_reconciliation(
    OperationReconciliationWorker &worker, bool trade_event_gap,
    bool deadline_expired) {
    if (!state_.valid())
        return result_for(OwnerStepStatus::invalid_request);
    if ((state_.slice.state != managed_trade::OperationState::submitting &&
         state_.slice.state != managed_trade::OperationState::partially_filled) ||
        state_.slice.kind != managed_trade::OperationKind::close)
        return result_for(OwnerStepStatus::invalid_state, current_key());

    const auto key = current_key();
    if (!key)
        return result_for(OwnerStepStatus::invalid_request);
    if (worker.key() != *key)
        return result_for(OwnerStepStatus::invalid_request, key,
                          journal_.find(*key));
    const auto current = journal_.find(*key);
    if (!current || current->operation_kind != OperationKind::close ||
        !current->reconciliation_descriptor)
        return result_for(OwnerStepStatus::invalid_state, key, current);
    const auto settled_state = current->reconciliation_descriptor->settled_state;
    if (settled_state != OperationState::filled &&
        settled_state != OperationState::partially_filled)
        return result_for(OwnerStepStatus::invalid_state, key, current);

    const auto cycle = worker.step(trade_event_gap, deadline_expired);
    auto result = result_for(OwnerStepStatus::durable_failure, key, cycle.record);
    if (!result.record)
        result.record = journal_.find(*key);

    switch (cycle.status) {
    case OperationReconciliationStatus::pending:
    case OperationReconciliationStatus::not_observed:
    case OperationReconciliationStatus::trade_event_gap:
        result.status = OwnerStepStatus::awaiting_reconciliation;
        return result;
    case OperationReconciliationStatus::account_mismatch:
    case OperationReconciliationStatus::ambiguous:
        if (!cycle.record ||
            !has_observation_provenance(cycle, worker, *key, *cycle.record)) {
            result.status = OwnerStepStatus::ambiguous;
            return result;
        }
        if (cycle.record->operation_state != OperationState::ambiguous)
            return result;
        {
            auto candidate = state_;
            if (candidate.record_unknown() != managed_trade::MutationStatus::applied ||
                candidate.reconcile() != managed_trade::MutationStatus::applied)
                return result;
            state_ = std::move(candidate);
        }
        result.status = OwnerStepStatus::ambiguous;
        return result;
    case OperationReconciliationStatus::invalid_request:
        result.status = OwnerStepStatus::invalid_request;
        return result;
    case OperationReconciliationStatus::operation_not_found:
    case OperationReconciliationStatus::invalid_state:
        result.status = OwnerStepStatus::invalid_state;
        return result;
    case OperationReconciliationStatus::persistence_failed:
        return result;
    case OperationReconciliationStatus::confirmed:
        if (!cycle.record || cycle.record->operation_kind != OperationKind::close ||
            !has_observation_provenance(cycle, worker, *key, *cycle.record))
            break;
        {
            auto candidate = state_;
            managed_trade::Volume durable_volume = 0;
            managed_trade::Volume applied_volume = 0;
            OperationState target_state = OperationState::partially_filled;
            if (state_.slice.state == managed_trade::OperationState::submitting) {
                if (cycle.record->operation_state != OperationState::reconciling)
                    break;
                const auto executed = history_deal_volume(
                    cycle, worker, *cycle.record, DealDirection::exit);
                if (!executed || *executed == 0 ||
                    *executed > state_.slice.requested_volume ||
                    *executed > state_.open_volume)
                    break;
                applied_volume = *executed;
                target_state = *executed == state_.slice.requested_volume
                                   ? OperationState::filled
                                   : OperationState::partially_filled;
                if (candidate.record_fill(applied_volume) !=
                        managed_trade::MutationStatus::applied ||
                    candidate.reconcile() != managed_trade::MutationStatus::applied)
                    break;
                durable_volume = applied_volume;
            } else {
                if (cycle.record->operation_state != OperationState::partially_filled)
                    break;
                const auto cumulative = history_deal_volume(
                    cycle, worker, *cycle.record, DealDirection::exit);
                if (!cumulative || *cumulative < cycle.record->settled_volume ||
                    *cumulative > state_.slice.requested_volume)
                    break;
                applied_volume = *cumulative - cycle.record->settled_volume;
                if (applied_volume == 0 ? !final_partial(*cycle.record, cycle, *cumulative) :
                    candidate.observe_close_remainder(applied_volume) != managed_trade::MutationStatus::applied)
                    break;
                durable_volume = *cumulative;
                target_state = candidate.slice.state ==
                                       managed_trade::OperationState::filled
                                   ? OperationState::filled
                                   : OperationState::partially_filled;
            }
            std::vector<ManagedExitDeal> exits;
            if (cycle.record->request_encoding == RequestPayloadEncoding::typed_managed_close) {
                if (!ownership_ || !cycle.observation || !cycle.observation->refresh.sample)
                    return result;
                auto consumed = ownership_->prove_exits(
                    *cycle.record, cycle.observation->refresh.sample->batch(), durable_volume);
                if (!consumed)
                    return result;
                exits = std::move(*consumed);
            }
            const auto final = final_partial(*cycle.record, cycle, durable_volume);
            candidate.slice.remainder_final = final;
            const auto transitioned = fenced_settlement_transition(
                *key, target_state, durable_volume, final, std::move(exits));
            if (!transitioned || !transitioned->accepted())
                return result;
            state_ = std::move(candidate);
            result.record = transitioned->record;
            result.status = target_state == OperationState::filled
                                 ? OwnerStepStatus::completed
                                 : OwnerStepStatus::partially_filled;
            return result;
        }
        result.status = OwnerStepStatus::awaiting_reconciliation;
        return result;
    }

    if (cycle.status == OperationReconciliationStatus::confirmed)
        result.status = OwnerStepStatus::awaiting_reconciliation;
    return result;
}

OwnerStepResult ManagedTradeOwner::settle_cancel_reconciliation(
    OperationReconciliationWorker &worker, bool trade_event_gap,
    bool deadline_expired) {
    if (!state_.valid())
        return result_for(OwnerStepStatus::invalid_request);
    if (state_.slice.state != managed_trade::OperationState::submitting ||
        state_.slice.kind != managed_trade::OperationKind::cancel)
        return result_for(OwnerStepStatus::invalid_state, current_key());

    const auto key = current_key();
    if (!key)
        return result_for(OwnerStepStatus::invalid_request);
    if (worker.key() != *key)
        return result_for(OwnerStepStatus::invalid_request, key,
                          journal_.find(*key));
    const auto current = journal_.find(*key);
    if (!current || current->operation_kind != OperationKind::cancel ||
        !current->reconciliation_descriptor ||
        current->reconciliation_descriptor->settled_state != OperationState::cancelled)
        return result_for(OwnerStepStatus::invalid_state, key, current);
    const auto open_record = current_open_record_for_cancel();
    if (!open_record)
        return result_for(OwnerStepStatus::invalid_state, key, current);

    const auto cycle = worker.step(trade_event_gap, deadline_expired);
    auto result = result_for(OwnerStepStatus::durable_failure, key, cycle.record);
    if (!result.record)
        result.record = journal_.find(*key);

    switch (cycle.status) {
    case OperationReconciliationStatus::pending:
    case OperationReconciliationStatus::not_observed:
    case OperationReconciliationStatus::trade_event_gap:
        result.status = OwnerStepStatus::awaiting_reconciliation;
        return result;
    case OperationReconciliationStatus::account_mismatch:
    case OperationReconciliationStatus::ambiguous:
        if (!cycle.record ||
            !has_observation_provenance(cycle, worker, *key, *cycle.record)) {
            result.status = OwnerStepStatus::ambiguous;
            return result;
        }
        if (cycle.record->operation_state != OperationState::ambiguous)
            return result;
        {
            auto candidate = state_;
            if (candidate.record_unknown() != managed_trade::MutationStatus::applied ||
                candidate.reconcile() != managed_trade::MutationStatus::applied)
                return result;
            state_ = std::move(candidate);
        }
        result.status = OwnerStepStatus::ambiguous;
        return result;
    case OperationReconciliationStatus::invalid_request:
        result.status = OwnerStepStatus::invalid_request;
        return result;
    case OperationReconciliationStatus::operation_not_found:
    case OperationReconciliationStatus::invalid_state:
        result.status = OwnerStepStatus::invalid_state;
        return result;
    case OperationReconciliationStatus::persistence_failed:
        return result;
    case OperationReconciliationStatus::confirmed:
        if (!cycle.record || cycle.record->operation_kind != OperationKind::cancel ||
            cycle.record->operation_state != OperationState::reconciling ||
            !has_observation_provenance(cycle, worker, *key, *cycle.record))
            break;
        if (cycle.record->request_encoding == RequestPayloadEncoding::typed_managed_cancel)
            return settle_return_removal(*cycle.record, *open_record, cycle, worker);
        {
            const auto cumulative = cancel_cumulative_entry_volume(
                cycle, worker, *open_record);
            if (!cumulative || *cumulative < open_record->settled_volume ||
                !open_record->reconciliation_descriptor ||
                *cumulative >
                    open_record->reconciliation_descriptor->requested_volume)
                break;
            const auto late_fill = *cumulative - open_record->settled_volume;
            auto candidate = state_;
            if (late_fill != 0 &&
                (late_fill > candidate.pending_remainder_volume ||
                 candidate.observe_cancel_remainder(late_fill) !=
                     managed_trade::MutationStatus::applied))
                break;
            if (late_fill != 0) {
                const auto open_state =
                    *cumulative == open_record->reconciliation_descriptor->requested_volume
                        ? OperationState::filled
                        : OperationState::partially_filled;
                const auto open_transition = journal_.transition_operation(
                    open_record->key, open_state, *cumulative);
                if (!open_transition.accepted())
                    break;
            }
            if (candidate.record_cancel_accepted() !=
                    managed_trade::MutationStatus::applied ||
                candidate.reconcile() != managed_trade::MutationStatus::applied)
                break;
            const auto transitioned = journal_.transition_operation(
                *key, OperationState::cancelled);
            if (!transitioned.accepted())
                break;
            state_ = std::move(candidate);
            result.record = transitioned.record;
            result.status = OwnerStepStatus::completed;
            return result;
        }
        result.status = OwnerStepStatus::awaiting_reconciliation;
        return result;
    }

    if (cycle.status == OperationReconciliationStatus::confirmed)
        result.status = OwnerStepStatus::awaiting_reconciliation;
    return result;
}

OwnerStepResult ManagedTradeOwner::settle_return_removal(
    const OperationRecord &remove, const OperationRecord &parent,
    const OperationReconciliationCycle &cycle, OperationReconciliationWorker &worker) {
    auto result = result_for(OwnerStepStatus::awaiting_reconciliation, remove.key, remove);
    const auto binding = decode_typed_managed_open_binding(remove.request_payload);
    if (!ownership_ || !binding || !binding->cancel || !matches_return_source(*binding, parent) ||
        !cycle.observation || !cycle.observation->refresh.sample)
        return result;
    const auto &target = *binding->cancel;
    const auto &batch = cycle.observation->refresh.sample->batch();
    const auto direction = target.reducing ? DealDirection::exit : DealDirection::entry;
    const auto cumulative = history_deal_volume(cycle, worker, parent, direction);
    if (!cumulative || *cumulative < parent.settled_volume ||
        return_order_evidence(parent, batch, target.identifier, *cumulative) !=
            ManagedOrderEvidence::cancelled)
        return result;

    auto candidate = state_;
    const auto delta = *cumulative - parent.settled_volume;
    if (delta && candidate.observe_cancel_remainder(delta, target.reducing) !=
                     managed_trade::MutationStatus::applied)
        return result;
    if (candidate.record_cancel_accepted() != managed_trade::MutationStatus::applied ||
        candidate.reconcile() != managed_trade::MutationStatus::applied)
        return result;

    // Finalize the actual execution first. A crash here leaves an observation-only
    // REMOVE whose next pass replays this parent without applying the delta twice.
    if (!parent.remainder_final) {
        std::vector<ManagedExitDeal> exits;
        if (target.reducing) {
            auto observed = ownership_->prove_exits(parent, batch, *cumulative);
            if (!observed)
                return result;
            exits = std::move(*observed);
        } else if (!publish_open(parent, worker.graph(), *cumulative)) {
            return result;
        }
        const auto settled = fenced_settlement_transition(parent.key, OperationState::partially_filled,
                                                           *cumulative, true, std::move(exits));
        if (!settled || !settled->accepted())
            return result;
    } else if (delta) {
        return result;
    }
    const auto done = fenced_settlement_transition(remove.key, OperationState::cancelled, std::nullopt);
    if (!done || !done->accepted())
        return result;
    state_ = std::move(candidate);
    return result_for(OwnerStepStatus::completed, remove.key, done->record);
}

bool ManagedTradeOwner::mark_journal_reconciling(const OperationKey &key) {
    auto record = journal_.find(key);
    if (!record || !journal_at_least_dispatching(record->journal_state))
        return false;

    if (record->journal_state != JournalState::reconciling) {
        const auto journal_state = journal_.transition_journal(
            key, JournalState::reconciling);
        if (!journal_state.accepted())
            return false;
        record = journal_state.record;
    }
    return record.has_value();
}

bool ManagedTradeOwner::state_to_submitting(
    managed_trade::ManagedTradeState *candidate) const {
    return candidate &&
           (candidate->slice.state == managed_trade::OperationState::submitting ||
            candidate->enter_submitting() == managed_trade::MutationStatus::applied);
}

bool ManagedTradeOwner::has_observation_provenance(
    const OperationReconciliationCycle &cycle,
    const OperationReconciliationWorker &worker, const OperationKey &key,
    const OperationRecord &record) const {
    if (!record.valid() || record.key != key || !cycle.observation ||
        !cycle.observation->refresh.apply.accepted() ||
        !cycle.observation->refresh.sample)
        return false;

    const auto &sample = *cycle.observation->refresh.sample;
    if (sample.batch().account != key.account || sample.graph_instance_id() == 0 ||
        sample.graph_revision() == 0 ||
        sample.graph_instance_id() != worker.graph().instance_id() ||
        sample.graph_revision() != worker.graph().revision() ||
        sample.graph_revision() != cycle.observation->reconciliation.evaluated_revision)
        return false;
    const auto &baseline = worker.effective_baseline();
    if (!baseline || baseline->account() != key.account ||
        baseline->graph_instance_id() != sample.graph_instance_id() ||
        sample.graph_revision() <= baseline->graph_revision())
        return false;

    const auto durable = journal_.find(key);
    return durable && durable->key == record.key &&
           durable->revision == record.revision &&
           durable->journal_state == record.journal_state &&
           durable->operation_state == record.operation_state;
}

bool ManagedTradeOwner::lease_held() const {
    const auto token = lease_.held_fencing_token(account_);
    return session_fencing_token_ != 0 && token && *token == session_fencing_token_;
}

std::optional<JournalMutationResult>
ManagedTradeOwner::fenced_settlement_transition(
    const OperationKey &key, OperationState target_state,
    std::optional<std::uint64_t> settled_volume, bool remainder_final, std::vector<ManagedExitDeal> exits) const {
    if (!lease_held())
        return std::nullopt;

    std::optional<JournalMutationResult> transitioned;
    const bool fenced = lease_.with_fencing_capability(
        account_, session_fencing_token_, [&] {
            transitioned = journal_.transition_operation(key, target_state,
                                                         settled_volume, remainder_final, std::move(exits));
        });
    if (!fenced || !transitioned)
        return std::nullopt;
    return transitioned;
}

std::optional<ManagedTradeOwner::HistoryDealAttributionContext>
ManagedTradeOwner::history_deal_attribution_context(
    const OperationReconciliationCycle &cycle,
    const OperationReconciliationWorker &worker,
    const OperationRecord &record, DealDirection direction) const {
    if (!cycle.observation || !cycle.observation->refresh.sample ||
        !record.reconciliation_descriptor)
        return std::nullopt;

    const auto &sample = *cycle.observation->refresh.sample;
    if (!observes(sample.batch().observed_domains,
                  ObservationDomain::history_deals) ||
        !sample.batch().history_deals_window)
        return std::nullopt;

    const auto &baseline = worker.effective_baseline();
    if (!baseline || !baseline->valid() ||
        worker.graph().domain_revision(ObservationDomain::history_deals) <=
            baseline->history_deals_revision())
        return std::nullopt;

    std::optional<ObservationWindow> requested_window;
    std::vector<std::uint64_t> anchor_tickets;
    std::size_t history_deal_predicate_count = 0;
    constexpr std::uint64_t kRequiredDealFields =
        MT5BRIDGE_DEAL_KNOWN_TICKET | MT5BRIDGE_DEAL_KNOWN_ORDER_TICKET |
        MT5BRIDGE_DEAL_KNOWN_POSITION_ID | MT5BRIDGE_DEAL_KNOWN_ENTRY |
        MT5BRIDGE_DEAL_KNOWN_VOLUME | MT5BRIDGE_DEAL_KNOWN_TIME;
    for (const auto &predicate : record.reconciliation_descriptor->predicates) {
        if (predicate.kind != ReconciliationPredicateKind::history_deal_present)
            continue;
        ++history_deal_predicate_count;
        if (history_deal_predicate_count != 1 || predicate.ticket != 0 ||
            predicate.correlation_id == 0)
            return std::nullopt;
        if (!predicate.history_window)
            return std::nullopt;
        if (!requested_window)
            requested_window = predicate.history_window;
        else if (requested_window->from_msc != predicate.history_window->from_msc ||
                 requested_window->to_msc != predicate.history_window->to_msc)
            return std::nullopt;

        std::size_t matching_bindings = 0;
        std::uint64_t ticket = 0;
        for (const auto &binding : record.reconciliation_bindings) {
            if (binding.correlation_id != predicate.correlation_id)
                continue;
            ++matching_bindings;
            if (!binding.valid() || ticket != 0)
                return std::nullopt;
            ticket = binding.broker_ticket;
        }
        if (matching_bindings != 1 || ticket == 0)
            return std::nullopt;
        anchor_tickets.push_back(ticket);
    }
    if (!requested_window || anchor_tickets.empty() ||
        sample.batch().history_deals_window->from_msc > requested_window->from_msc ||
        sample.batch().history_deals_window->to_msc < requested_window->to_msc ||
        !worker.graph().history_deals_covered(
            *requested_window, baseline->history_deals_revision()))
        return std::nullopt;

    std::uint64_t order_ticket = 0;
    std::uint64_t position_id = 0;
    bool order_selected = false;
    std::uint64_t bound_order_ticket = 0;
    for (const auto &predicate : record.reconciliation_descriptor->predicates) {
        if (predicate.kind != ReconciliationPredicateKind::active_order_present &&
            predicate.kind != ReconciliationPredicateKind::broker_order_present &&
            predicate.kind != ReconciliationPredicateKind::history_order_present)
            continue;
        std::uint64_t resolved = predicate.ticket;
        if (resolved == 0) {
            for (const auto &binding : record.reconciliation_bindings) {
                if (binding.correlation_id == predicate.correlation_id) {
                    resolved = binding.broker_ticket;
                    break;
                }
            }
        }
        if (resolved == 0 ||
            (bound_order_ticket != 0 && bound_order_ticket != resolved))
            return std::nullopt;
        bound_order_ticket = resolved;
    }
    const auto deals = worker.graph().history_deals();
    for (const auto anchor : anchor_tickets) {
        const auto found = std::find_if(
            deals.begin(), deals.end(), [anchor](const Mt5DealSnapshot &deal) {
                return deal.ticket == anchor;
            });
        const auto role = found == deals.end()
                              ? ManagedHistoryDealRole::unknown
                              : classify_history_deal(found->entry);
        const bool valid_direction =
            found != deals.end() &&
            matches_history_deal_direction(
                role, direction == DealDirection::entry);
        if (found == deals.end() ||
            worker.graph().history_deal_evidence_revision(found->ticket) <=
                baseline->history_deals_revision() ||
            (found->known_fields & kRequiredDealFields) != kRequiredDealFields ||
            found->order_ticket == 0 ||
            (bound_order_ticket != 0 && found->order_ticket != bound_order_ticket) ||
            found->position_id == 0 ||
            found->time_msc < requested_window->from_msc ||
            found->time_msc > requested_window->to_msc ||
            !valid_direction)
            return std::nullopt;
        if (!order_selected) {
            order_ticket = found->order_ticket;
            position_id = found->position_id;
            order_selected = true;
        } else if (order_ticket != found->order_ticket ||
                   position_id != found->position_id) {
            return std::nullopt;
        }
    }

    return HistoryDealAttributionContext{*requested_window, order_ticket,
                                         position_id};
}

bool ManagedTradeOwner::publish_open(const OperationRecord &record, const ObservationGraph &graph,
                                     std::uint64_t executed) const {
    if (record.request_encoding == RequestPayloadEncoding::opaque)
        return true;
    const auto binding = decode_typed_managed_open_binding(record.request_payload);
    if (!ownership_ || !binding || !lease_held())
        return false;
    if (binding->quantity_domain == ManagedQuantityDomain::whole_lots)
        return true;
    bool published = false;
    return lease_.with_fencing_capability(account_, session_fencing_token_, [&] {
        published = ownership_->publish_open(record, graph, executed);
    }) && published;
}

std::optional<managed_trade::Volume> ManagedTradeOwner::history_deal_volume(
    const OperationReconciliationCycle &cycle,
    const OperationReconciliationWorker &worker,
    const OperationRecord &record, DealDirection direction) const {
    const auto context = history_deal_attribution_context(cycle, worker, record, direction);
    const auto &baseline = worker.effective_baseline();
    if (!context || !baseline)
        return std::nullopt;
    constexpr std::uint64_t required =
        MT5BRIDGE_DEAL_KNOWN_TICKET | MT5BRIDGE_DEAL_KNOWN_ORDER_TICKET |
        MT5BRIDGE_DEAL_KNOWN_POSITION_ID | MT5BRIDGE_DEAL_KNOWN_ENTRY |
        MT5BRIDGE_DEAL_KNOWN_VOLUME | MT5BRIDGE_DEAL_KNOWN_TIME;
    const auto binding = record.request_encoding == RequestPayloadEncoding::opaque
        ? std::optional<TypedManagedOpenBinding>{}
        : decode_typed_managed_open_binding(record.request_payload);
    if (!binding && record.request_encoding != RequestPayloadEncoding::opaque)
        return std::nullopt;
    std::uint64_t total = 0;
    long double legacy_lots = 0;
    // The graph is ticket-keyed. Each complete new history sample must repeat
    // all contributing tickets; stale rows retained by the graph are not proof.
    for (const auto &deal : worker.graph().history_deals()) {
        if (deal.order_ticket != context->order_ticket ||
            deal.time_msc < context->requested_window.from_msc ||
            deal.time_msc > context->requested_window.to_msc)
            continue;
        const auto fresh = worker.graph().history_deal_evidence_revision(deal.ticket) >
                           baseline->history_deals_revision();
        if (binding && (!fresh || deal.position_id != context->position_id ||
                        !(deal.known_fields & MT5BRIDGE_DEAL_KNOWN_TYPE) ||
                        !(deal.known_fields & MT5BRIDGE_DEAL_KNOWN_SYMBOL) ||
                        deal.type != binding->side || deal.symbol != binding->symbol))
            return std::nullopt;
        if (deal.position_id != context->position_id || (!fresh && record.settled_volume == 0))
            continue;
        if ((deal.known_fields & required) != required)
            return std::nullopt;
        const auto role = classify_history_deal(deal.entry);
        if (role == ManagedHistoryDealRole::inout)
            return std::nullopt;
        if (!matches_history_deal_direction(role, direction == DealDirection::entry)) {
            if (binding)
                return std::nullopt;
            continue;
        }
        if (binding && binding->quantity_domain == ManagedQuantityDomain::nanolots) {
            const auto quantity = exact_observed_quantity(deal.volume, binding->broker_volume);
            if (!quantity || quantity->managed_logical_units() > binding->logical_volume - total)
                return std::nullopt;
            total += quantity->managed_logical_units();
        } else {
            if (!std::isfinite(deal.volume) || deal.volume <= 0.0)
                return std::nullopt;
            legacy_lots += static_cast<long double>(deal.volume);
        }
    }
    if (binding && binding->filling == 2 &&
        (!cycle.observation || !cycle.observation->refresh.sample ||
         return_order_evidence(record, cycle.observation->refresh.sample->batch(),
                               context->position_id, total) == ManagedOrderEvidence::inconsistent))
        return std::nullopt;
    if (total)
        return total;
    // Preserve the original aggregate whole-lot contract for legacy requests.
    if (!(legacy_lots > 0) || std::floor(legacy_lots) != legacy_lots ||
        legacy_lots >= std::ldexp(1.0L, 64))
        return std::nullopt;
    return static_cast<managed_trade::Volume>(legacy_lots);
}

} // namespace mt5bridge::dispatch
