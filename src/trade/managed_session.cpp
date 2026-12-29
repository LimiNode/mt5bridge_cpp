/// \file managed_session.cpp
/// \brief Coordinates sealed intent, one-shot execution and observation-only restart.

#include "managed_session.hpp"
#if defined(MT5BRIDGE_INTERNAL_TESTING)
#include "file_journal_store_test_support.hpp"
#include "managed_execution_trace.hpp"
#endif

#include <algorithm>
#include <chrono>
#include <limits>
#include <map>
#include <utility>

namespace mt5bridge::trade {
namespace {

using State = managed_trade::ManagedTradeState;
using Status = SessionStatus;
using Applied = managed_trade::MutationStatus;
using Step = dispatch::OwnerStepStatus;

/// \brief Immutable setup and result-anchor interval captured before submission.
ObservationWindow current_window(std::int64_t now) {
    constexpr std::int64_t day = 86400000;
    return {now - day, now + day};
}

/// \brief Keep the original lower bound and refresh both complete history domains together.
void extend_history(ObservationCollectionRequest &collection, std::int64_t until) {
    auto &window = collection.history_deals_window.value();
    window.to_msc = (std::max)(window.to_msc, until);
    collection.history_orders_window = window;
}

/// \brief Require both order and execution; only a validated OPEN can observe the latter later.
ReconciliationDescriptor make_descriptor(
    const OperationKey &key, const ReconciliationBaseline &baseline,
    ObservationWindow window, const dispatch::TypedManagedOpenBinding &binding) {
    if (binding.cancel) {
        auto absent = expect_reconciliation_transition(
            ReconciliationPredicateKind::active_order_absent, binding.cancel->order, true,
            ReconciliationTransition::present_to_absent, 0, std::nullopt);
        return {key.account, baseline, {absent}, OperationState::cancelled,
                key.trade_id, key.operation_id, binding.requested_volume()};
    }
    const auto present = [&](ReconciliationPredicateKind kind, std::uint64_t correlation) {
        return expect_reconciliation_transition(kind, std::nullopt, false,
            ReconciliationTransition::absent_to_present, correlation, window);
    };
    return {key.account, baseline,
            {present(binding.filling == 2
                         ? ReconciliationPredicateKind::broker_order_present
                         : ReconciliationPredicateKind::history_order_present, 1),
             present(ReconciliationPredicateKind::history_deal_present, 2)},
            OperationState::filled, key.trade_id, key.operation_id, binding.requested_volume()};
}

/// \brief Require one complete order/deal window and stable correlation identifiers.
std::optional<ObservationWindow> bound_window(const OperationRecord &record) {
    if (!record.reconciliation_descriptor)
        return std::nullopt;
    const auto &descriptor = *record.reconciliation_descriptor;
    const auto &predicates = descriptor.predicates;
    if (!descriptor.valid() || descriptor.settled_state != OperationState::filled ||
        predicates.size() != 2 || !predicates.front().history_window ||
        (predicates[0].kind != ReconciliationPredicateKind::history_order_present &&
         predicates[0].kind != ReconciliationPredicateKind::broker_order_present) ||
        predicates[1].kind != ReconciliationPredicateKind::history_deal_present)
        return std::nullopt;
    const auto window = *predicates.front().history_window;
    for (std::size_t i = 0; i < predicates.size(); ++i) {
        const auto &p = predicates[i];
        if (p.ticket != 0 || p.correlation_id != i + 1 || *p.baseline_present ||
            p.expected_transition != ReconciliationTransition::absent_to_present ||
            !p.history_window || p.history_window->from_msc != window.from_msc ||
            p.history_window->to_msc != window.to_msc)
            return std::nullopt;
    }
    return window;
}

} // namespace

ManagedSession::ManagedSession(std::filesystem::path directory, AccountKey account)
    : account_(std::move(account)), store_(directory), lease_(directory, account_),
      journal_(store_), ownership_(store_, lease_), coordinator_(*this, account_),
      admission_(journal_, coordinator_.graph(), {}) {}

ManagedSession::~ManagedSession() {
    // One guard per reader, not one write per poll. A crash or failed cleanup
    // leaves uncertainty on disk instead of authorizing a later zero-fill.
    try {
        if (incomplete_read_ || !manager_ || !release_zero_guard() || !observing_)
            return;
        const auto record = journal_.find(*observing_);
        if (record && record->order_first && record->order_first->observing) {
            auto next = *record->order_first;
            next.observing = false;
            publish_observation(*record, std::move(next));
        }
    } catch (...) {
        // Shutdown cannot turn an uncertain read into a clean one.
    }
}

std::int64_t ManagedSession::history_now() const {
    using namespace std::chrono;
#if defined(MT5BRIDGE_INTERNAL_TESTING)
    if (history_now_msc)
        return *history_now_msc;
#endif
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

void ManagedSession::observe_dispatch(std::function<void(const SessionSnapshot &)> publish) {
    runtime_.entering_transport_ = [this, publish = std::move(publish)] {
        auto current = snapshot_;
        current.status = Status::dispatching;
        current.barrier_reached = true;
        publish(current);
    };
}

#if defined(MT5BRIDGE_INTERNAL_TESTING)
void ManagedSession::observe_commits(void (*hook)(const OperationRecord &), void (*opening)(const char *)) {
    WindowsSingleWriterLeaseTestAccess::after_commit = hook;
    WindowsSingleWriterLeaseTestAccess::after_opening_write = opening;
}
#endif

bool ManagedSession::bind(const State &state, ObservationWindow window) {
    ObservationCollectionRequest collection;
    collection.position_history_order = PositionHistoryOrder::positions_before_history_deals;
    collection.history_orders_window = window;
    collection.history_deals_window = window;
    manager_ = std::make_unique<dispatch::PrivateTradeManager>(
        state, account_, journal_, admission_, backend_, runtime_, lease_,
        runtime_, coordinator_, collection);
    return manager_->loop_.start().ready() && manager_->bind_session_state(state, &ownership_);
}

SessionSnapshot ManagedSession::snapshot(SessionStatus status) {
    if (dispute_)
        return snapshot_ = *dispute_;
    snapshot_.status = status;
    const auto *state = manager_ ? manager_->state() : nullptr;
    if (state && state->slice.operation_id != 0) {
        snapshot_.trade_id = state->trade_id.value;
        snapshot_.operation_id = state->slice.operation_id;
        snapshot_.requested = state->slice.requested_volume;
        snapshot_.executed = state->slice.result_volume;
        snapshot_.open = state->open_volume;
        snapshot_.pending = state->pending_remainder_volume;
        if (state->slice.kind == managed_trade::OperationKind::close &&
            state->slice.state == managed_trade::OperationState::partially_filled &&
            !state->slice.remainder_final)
            snapshot_.pending = state->slice.requested_volume - state->slice.result_volume;
        const auto record = journal_.find({account_, snapshot_.trade_id, snapshot_.operation_id});
        if (record && record->operation_kind == OperationKind::cancel &&
            state->slice.state != managed_trade::OperationState::cancelled) {
            const auto parent = journal_.find({account_, snapshot_.trade_id, snapshot_.operation_id - 1});
            if (parent && parent->reconciliation_descriptor && !parent->remainder_final)
                snapshot_.pending = parent->reconciliation_descriptor->requested_volume - parent->settled_volume;
        }
        snapshot_.barrier_reached = record && journal_at_least_dispatching(record->journal_state);
        if (!snapshot_.barrier_reached)
            snapshot_.retcode = 0;
        if (record) {
            snapshot_.operation = record->operation_kind;
            snapshot_.order_ticket = snapshot_.deal_ticket = 0;
            snapshot_.position_identifier = 0;
            if (record->operation_kind == OperationKind::cancel) {
                const auto removal = dispatch::decode_typed_managed_open_binding(record->request_payload);
                if (removal && removal->cancel) {
                    snapshot_.order_ticket = removal->cancel->order;
                    snapshot_.position_identifier = removal->cancel->identifier;
                }
            } else if (record->operation_kind == OperationKind::close) {
                const auto reduction = dispatch::decode_typed_managed_open_binding(record->request_payload);
                if (reduction && reduction->close)
                    snapshot_.position_identifier = reduction->close->identifier;
            }
            if (record->order_first || record->reconciliation_bindings.size() == 2) {
                snapshot_.order_ticket = record->reconciliation_bindings[0].broker_ticket;
                snapshot_.deal_ticket = record->deal_anchor();
                if (record->order_first && !record->order_first->terminal_empty() && !record->settled_volume)
                    snapshot_.pending = snapshot_.requested;
                for (const auto &deal : coordinator_.graph().history_deals()) {
                    if (record->operation_kind == OperationKind::open &&
                        deal.ticket == snapshot_.deal_ticket && deal.order_ticket == snapshot_.order_ticket)
                        snapshot_.position_identifier = deal.position_id;
                }
            }
            snapshot_.position_ticket = 0;
            if (snapshot_.open && snapshot_.position_identifier) {
                for (const auto &position : coordinator_.graph().positions())
                    if (position.identifier == snapshot_.position_identifier)
                        snapshot_.position_ticket = position.ticket;
            }
        }
    }
    return snapshot_;
}

SessionSnapshot ManagedSession::recover() {
    if (dispute_ || !release_zero_guard())
        return snapshot(Status::conflict);
    snapshot_ = {};
    manager_.reset();
    chain_.clear();
    zeros_.clear();
    if (!store_.ready() || !lease_.ready() || !runtime_.generation_)
        return snapshot(Status::unavailable);
    const auto recovery = journal_.recover_all();
    if (!recovery.accepted())
        return snapshot(Status::recovery_failed);
    std::map<TradeId, std::vector<OperationRecord>> trades;
    for (const auto &record : recovery.records()) {
        if (record.key.account != account_)
            continue;
        if (record.request_encoding == RequestPayloadEncoding::opaque ||
            !dispatch::typed_managed_open_record_valid(record))
            return snapshot(Status::conflict);
        trades[record.key.trade_id].push_back(record);
    }
    if (trades.empty())
        return snapshot(Status::idle);
    // History belongs to the account. Identify the sole active chain before
    // any earlier trade can read its executions, regardless of TradeId order.
    std::vector<std::pair<TradeId, Status>> history;
    const OperationRecord *interrupted = nullptr;
    auto active = trades.end();
    for (auto it = trades.begin(); it != trades.end(); ++it) {
        const auto &opening = it->second.front();
        if (opening.order_first && opening.order_first->kind == OpeningObservationKind::waiting &&
            it->second.size() != 1)
            return snapshot(Status::conflict);
        const auto &last = it->second.back();
        std::optional<Status> expected;
        if (last.order_first && last.order_first->terminal_empty()) {
            const auto binding = dispatch::decode_typed_managed_open_binding(last.request_payload);
            if (it->second.size() != 1 || !binding || binding->source_directory != store_.directory().u8string() ||
                !bound_window(last) || !runtime_.receipt_code(last) ||
                !zeros_.emplace(last.reconciliation_bindings.front().broker_ticket, last.key).second)
                return snapshot(Status::conflict);
            // A crash can leave the account fence on one trade and the
            // actual witness on another. Prefer the attributable receipt.
            if (!last.order_first->witnesses.empty()) {
                dispute_zero(last);
                return snapshot(Status::conflict);
            }
            if (last.order_first->observing)
                interrupted = &last;
            expected = Status::cancelled;
        } else if (last.operation_kind == OperationKind::open &&
                   last.operation_state == OperationState::rejected && !last.result_payload.empty()) {
            // A historical refusal stops blocking only after replay validates its receipt.
            if (it->second.size() != 1)
                return snapshot(Status::conflict);
            expected = Status::rejected;
        } else {
            const bool refused = last.operation_kind == OperationKind::cancel &&
                                 last.operation_state == OperationState::rejected && it->second.size() >= 2;
            const auto &exit = refused ? it->second[it->second.size() - 2] : last;
            if (exit.operation_kind == OperationKind::close && exit.settled_volume) {
                const auto closed = dispatch::decode_typed_managed_open_binding(exit.request_payload);
                if (closed && closed->close && closed->close->remaining == exit.settled_volume)
                    expected = refused ? Status::rejected : Status::closed;
            }
        }
        if (expected) {
            history.emplace_back(it->first, *expected);
            continue;
        }
        if (active != trades.end())
            return snapshot(Status::conflict);
        active = it;
    }
    if (interrupted) {
        dispute_zero(*interrupted);
        return snapshot(Status::conflict);
    }
    const auto *pending = active != trades.end() && active->second.front().order_first
        ? &active->second.front() : nullptr;
    for (const auto &[id, expected] : history) {
        const auto proof = restore_trade(trades.at(id), pending);
        if (pending && pending->order_first->kind == OpeningObservationKind::waiting &&
            proof.status == Status::reconciling) {
            // Report the pending receipt without reconciling past incomplete replay.
            return restore_trade(active->second, pending);
        }
        if (proof.status != expected || proof.open || proof.pending)
            return snapshot(Status::conflict);
    }
    chain_ = active == trades.end() ? trades.rbegin()->second : active->second;
    if (!reconcile_return_parent())
        return snapshot(Status::conflict);
    return restore_trade(chain_);
}

bool ManagedSession::reconcile_return_parent() {
    const auto &remove = chain_.back();
    if (remove.operation_kind != OperationKind::cancel ||
        remove.operation_state == OperationState::cancelled ||
        remove.operation_state == OperationState::ambiguous)
        return true;
    if (chain_.size() < 2)
        return false;
    auto &parent = chain_[chain_.size() - 2];
    if (parent.operation_state != OperationState::partially_filled || parent.remainder_final)
        return true;
    const auto binding = dispatch::decode_typed_managed_open_binding(remove.request_payload);
    if (!binding || !dispatch::matches_return_source(*binding, parent) ||
        (remove.operation_state == OperationState::rejected && remove.result_payload.empty()) ||
        (!remove.result_payload.empty() && !runtime_.receipt_code(remove)))
        return false;

    // REMOVE has no deals. Settle the verified source before replaying the
    // removal itself, without inferring an outcome from order absence.
    const std::vector<OperationRecord> prefix(chain_.begin(), chain_.end() - 1);
    if (restore_trade(prefix).status != Status::partial)
        return false;
    const auto updated = observe_current();
    if (updated.status != Status::partial && updated.status != Status::filled &&
        updated.status != Status::closed)
        return false;
    const auto current = journal_.find(parent.key);
    if (!current || !dispatch::matches_return_source(*binding, *current))
        return false;
    parent = *current;
    return true;
}

SessionSnapshot ManagedSession::restore_trade(const std::vector<OperationRecord> &records,
                                              const OperationRecord *pending) {
    snapshot_ = {};
    manager_.reset();
    const auto &opening = records.front();
    const auto *waiting = pending && pending->order_first->kind == OpeningObservationKind::waiting
        ? &pending->key : nullptr;
    const auto origin = dispatch::decode_typed_managed_open_binding(opening.request_payload);
    State state;
    if (!origin || origin->close || opening.key.operation_id != 1 ||
        !State::initialize(&state, {opening.key.trade_id},
            origin->logical_volume, origin->logical_volume, 128))
        return snapshot(Status::recovery_failed);
    auto status = Status::idle;
    std::optional<ObservationWindow> scope;
    for (const auto &record : records) {
        const auto binding = dispatch::decode_typed_managed_open_binding(record.request_payload);
        if (!binding || record.key.operation_id != state.slice.operation_id + 1 ||
            binding->source_directory != store_.directory().u8string() ||
            binding->quantity_domain != origin->quantity_domain ||
            binding->symbol != origin->symbol ||
            (binding->close && (binding->side == origin->side ||
                                binding->close->remaining != state.open_volume ||
                                binding->close->opening_result_revision != opening.result_source_revision)))
            return snapshot(Status::conflict);
        snapshot_.trade_id = record.key.trade_id;
        snapshot_.operation_id = record.key.operation_id;
        snapshot_.operation = record.operation_kind;
        snapshot_.barrier_reached = journal_at_least_dispatching(record.journal_state);
        snapshot_.requested = binding->requested_volume();
        snapshot_.open = state.open_volume;
        snapshot_.domain = binding->quantity_domain;
        snapshot_.retcode = 0;
        if (!record.result_payload.empty()) {
            const auto code = runtime_.receipt_code(record);
            if (!code)
                return snapshot(Status::conflict);
            snapshot_.retcode = *code;
        }
        if (binding->cancel) {
            if (!scope || record.key.operation_id < 2)
                return snapshot(Status::conflict);
            const auto &source = records[record.key.operation_id - 2];
            if (!dispatch::matches_return_source(*binding, source))
                return snapshot(Status::conflict);
            if (!snapshot_.barrier_reached) {
                snapshot_.order_ticket = binding->cancel->order;
                snapshot_.position_identifier = binding->cancel->identifier;
                snapshot_.pending = source.remainder_final ? 0 :
                    source.reconciliation_descriptor->requested_volume - source.settled_volume;
                return snapshot(Status::blocked);
            }
            const bool rejected = record.operation_state == OperationState::rejected;
            if ((rejected && record.result_payload.empty()) ||
                state.restore_cancel_reconciliation(record.key.operation_id, binding->requested_volume(),
                                                    rejected) != Applied::applied)
                return snapshot(Status::conflict);
            if (record.operation_state == OperationState::cancelled) {
                if (!source.remainder_final ||
                    state.record_cancel_accepted() != Applied::applied ||
                    state.reconcile() != Applied::applied)
                    return snapshot(Status::conflict);
                status = Status::cancelled;
            } else if (rejected) {
                status = Status::rejected;
            } else {
                status = record.operation_state == OperationState::ambiguous
                    ? Status::conflict : Status::reconciling;
            }
            continue;
        }
        if (!snapshot_.barrier_reached)
            return snapshot(Status::blocked);
        scope = bound_window(record);
        if (!scope)
            return snapshot(Status::recovery_failed);
        if (waiting && record.key == *waiting) {
            // Projection only: even a lost writer lease must not expose the
            // preceding trade's flat state in place of this pending OPEN.
            snapshot_.order_ticket = record.reconciliation_bindings.front().broker_ticket;
            snapshot_.pending = snapshot_.requested;
            return snapshot(Status::reconciling);
        }
        if (record.order_first && record.order_first->terminal_empty()) {
            if (records.size() != 1 || !bind(state, *scope))
                return snapshot(Status::conflict);
            auto collection = manager_->collection_;
            extend_history(collection, history_now());
            snapshot_.order_ticket = record.reconciliation_bindings.front().broker_ticket;
            try {
                const auto sample = read_history(collection, pending);
                if (!sample && waiting)
                    return snapshot(Status::reconciling);
                if (sample && dispatch::observe_opening_order(record, sample->batch(), history_now(),
                        dispatch::OpeningRead::replay_zero) == record.order_first)
                    return snapshot(Status::cancelled);
            } catch (const std::exception &) {
                return snapshot(waiting && incomplete_read_ ? Status::reconciling : Status::conflict);
            }
            return snapshot(Status::conflict);
        }
        if (record.settled_volume) {
            if (!dispatch::ManagedTradeOwner::replay_settlement(state, record))
                return snapshot(Status::recovery_failed);
            status = record.operation_state == OperationState::filled ? Status::filled : Status::partial;
            if (state.close_obligation.satisfied)
                status = Status::closed;
            continue;
        }
        const auto started = binding->close ?
            dispatch::ManagedTradeOwner::start_close(state, binding->logical_volume) :
            state.start_open_slice(binding->logical_volume) == Applied::applied;
        if (!started || state.enter_submitting() != Applied::applied)
            return snapshot(Status::recovery_failed);
        if (record.operation_state == OperationState::rejected && !record.result_payload.empty()) {
            if (state.record_rejected() != Applied::applied || state.reconcile() != Applied::applied)
                return snapshot(Status::recovery_failed);
            status = Status::rejected;
        } else {
            status = record.operation_state == OperationState::ambiguous
                         ? Status::conflict : Status::reconciling;
        }
    }
    if (!scope || !bind(state, *scope))
        return snapshot(Status::recovery_failed);
    if (origin->quantity_domain == dispatch::ManagedQuantityDomain::nanolots &&
        (status == Status::filled || status == Status::closed || status == Status::cancelled ||
         records.back().remainder_final ||
         (status == Status::rejected && (state.open_volume || state.close_obligation.satisfied)))) {
        try {
            auto collection = manager_->collection_;
            extend_history(collection, current_window(history_now()).to_msc);
            const auto sample = read_history(collection, pending);
            if (!sample && waiting)
                return snapshot(Status::reconciling);
            if (!sample || !ownership_.inspect(records, sample->batch(), state.close_obligation.satisfied))
                return snapshot(Status::conflict);
        } catch (const std::exception &) {
            return snapshot(waiting && incomplete_read_ ? Status::reconciling : Status::conflict);
        }
    }
    return snapshot(status);
}

SessionSnapshot ManagedSession::duplicate(const OperationRecord &prior) const {
    auto result = snapshot_;
    if (prior.key.operation_id == result.operation_id)
        return result;
    // A verified chain cannot continue past a fully closed position.
    switch (prior.operation_state) {
    case OperationState::partially_filled: result.replay_status = Status::partial; break;
    case OperationState::filled: result.replay_status = Status::filled; break;
    case OperationState::cancelled: result.replay_status = Status::cancelled; break;
    case OperationState::rejected: result.replay_status = Status::rejected; break;
    default: result.replay_status = Status::blocked; break;
    }
    return result;
}

SessionSnapshot ManagedSession::close(
    std::uint64_t trade_id, std::uint64_t operation_id, std::uint64_t nanolots,
    dispatch::ManagedOpenFilling filling, dispatch::ManagedExecution execution,
    std::optional<std::uint32_t> deviation_points) {
    const auto previous = recover();
    if (!manager_ || !manager_->state() || chain_.empty() ||
        trade_id != previous.trade_id || !operation_id ||
        previous.domain != dispatch::ManagedQuantityDomain::nanolots)
        return snapshot(Status::blocked);
    if (previous.status == Status::conflict || previous.status == Status::recovery_failed)
        return previous;
    if (operation_id <= previous.operation_id) {
        const auto &record = chain_.at(operation_id - 1);
        const auto prior = dispatch::decode_typed_managed_open_binding(record.request_payload);
        if (!prior || !prior->close || prior->logical_volume != nanolots ||
            prior->filling != static_cast<std::uint32_t>(filling) ||
            prior->execution_mode != static_cast<std::uint32_t>(execution) ||
            prior->deviation_points != deviation_points)
            return snapshot(Status::conflict);
        return duplicate(record);
    }
    if (operation_id != previous.operation_id + 1 || operation_id > 128 ||
        !nanolots || nanolots > previous.open || previous.pending ||
        !(previous.status == Status::filled || previous.status == Status::rejected ||
          previous.status == Status::cancelled ||
          (previous.status == Status::partial && chain_.back().remainder_final)))
        return snapshot(Status::blocked);

    const auto original = dispatch::decode_typed_managed_open_binding(chain_.front().request_payload);
    if (!original)
        return snapshot(Status::conflict);
    auto window = current_window(history_now());
    window.from_msc = (std::min)(window.from_msc, manager_->collection_.history_deals_window->from_msc);
    manager_->collection_.history_deals_window = window;
    manager_->collection_.history_orders_window = window;
    try {
        const auto fresh = coordinator_.refresh(manager_->collection_);
        if (!fresh.sample)
            return snapshot(Status::conflict);
        const auto target = ownership_.inspect(chain_, fresh.sample->batch());
        if (!target || target->remaining != previous.open || !target->valid())
            return snapshot(Status::conflict);
        const auto side = original->side == 0 ? dispatch::ManagedOpenSide::sell
                                              : dispatch::ManagedOpenSide::buy;
        return prepare({account_, trade_id, operation_id},
            {account_, original->symbol, side, nanolots, filling, previous.domain,
             execution, deviation_points}, target);
    } catch (const std::exception &) {
        return snapshot(Status::conflict);
    }
}


SessionSnapshot ManagedSession::cancel(std::uint64_t trade_id, std::uint64_t operation_id) {
    const auto previous = recover();
    if (!manager_ || !manager_->state() || chain_.empty() || !operation_id ||
        previous.trade_id != trade_id || previous.status == Status::conflict)
        return snapshot(Status::blocked);
    if (operation_id <= previous.operation_id) {
        const auto &record = chain_.at(operation_id - 1);
        return record.operation_kind == OperationKind::cancel
            ? duplicate(record) : snapshot(Status::conflict);
    }
    const auto &parent = chain_.back();
    const auto binding = dispatch::decode_typed_managed_open_binding(parent.request_payload);
    if (previous.status != Status::partial || !previous.pending || !binding || binding->cancel ||
        binding->filling != 2 || operation_id != previous.operation_id + 1 || operation_id > 128 ||
        !parent.deal_anchor() || parent.remainder_final)
        return snapshot(Status::blocked);
    try {
        // REMOVE must prove the live remainder against the parent's entire history.
        extend_history(manager_->collection_, history_now());
        const auto fresh = coordinator_.refresh(manager_->collection_);
        if (!fresh.sample)
            return snapshot(Status::conflict);
        const auto &batch = fresh.sample->batch();
        const auto target = ownership_.inspect(chain_, batch);
        if (!target || !target->valid() || target->remaining != previous.open ||
            dispatch::managed_order_evidence(parent, batch, target->identifier, parent.settled_volume) !=
                dispatch::ManagedOrderEvidence::active)
            return snapshot(Status::conflict);
        const dispatch::ManagedRemainderTarget cancel_target{
            parent.reconciliation_bindings.front().broker_ticket, parent.result_source_revision,
            parent.settled_volume, target->identifier, target->ticket, target->remaining,
            binding->close.has_value()};
        return prepare({account_, trade_id, operation_id},
            {account_, binding->symbol, static_cast<dispatch::ManagedOpenSide>(binding->side),
             binding->logical_volume, dispatch::ManagedOpenFilling::return_order, previous.domain,
             static_cast<dispatch::ManagedExecution>(binding->execution_mode), binding->deviation_points},
            std::nullopt, cancel_target);
    } catch (const std::exception &) {
        return snapshot(Status::conflict);
    }
}

SessionSnapshot ManagedSession::open(
    std::uint64_t trade_id, const dispatch::TypedManagedOpenIntent &intent) {
    const auto previous = recover();
    if (previous.status == Status::conflict || previous.status == Status::recovery_failed ||
        previous.status == Status::unavailable)
        return previous;
    const OperationKey key{account_, trade_id, 1};
    if (const auto stored = journal_.find(key)) {
        const auto bound = dispatch::decode_typed_managed_open_binding(stored->request_payload);
        if (!bound || bound->key.account != intent.account || bound->symbol != intent.symbol ||
            bound->side != static_cast<std::uint32_t>(intent.side) ||
            bound->logical_volume != intent.logical_volume ||
            bound->quantity_domain != intent.quantity_domain ||
            bound->filling != static_cast<std::uint32_t>(intent.filling) ||
            bound->execution_mode != static_cast<std::uint32_t>(intent.execution) ||
            bound->deviation_points != intent.deviation_points)
            return snapshot(Status::conflict);
        return previous.trade_id == trade_id ? duplicate(*stored) : snapshot(Status::blocked);
    }
    if (previous.status != Status::idle && previous.status != Status::closed &&
        !(previous.status == Status::rejected && !previous.open) &&
        !(previous.status == Status::cancelled && previous.operation == OperationKind::open &&
          !previous.open && !previous.pending))
        return snapshot(Status::blocked);
    State initial;
    const auto window = current_window(history_now());
    if (intent.account != account_ || !key.valid() ||
        !State::initialize(&initial, {trade_id}, intent.logical_volume, intent.logical_volume, 128))
        return snapshot(Status::invalid_intent);
    if (!bind(initial, window))
        return snapshot(Status::unavailable);
    snapshot_ = {};
    snapshot_.domain = intent.quantity_domain;
    return prepare(key, intent, std::nullopt);
}

SessionSnapshot ManagedSession::prepare(
    const OperationKey &key, const dispatch::TypedManagedOpenIntent &intent,
    std::optional<dispatch::ManagedPositionTarget> close,
    std::optional<dispatch::ManagedRemainderTarget> cancel) {
    const auto window = *manager_->collection_.history_deals_window;
    SessionSnapshot result{};
    const bool held = manager_->loop_.with_dispatch_capability([&] {
        result = snapshot(Status::blocked);
        const auto source = collect_managed_open_capabilities(account_, intent.symbol, lease_);
        if (!source.snapshot || source.snapshot->runtime_generation() != runtime_.generation_ ||
            source.snapshot->data().account.trade_mode != 0)
            return;
        if (close) {
            const auto original = dispatch::decode_typed_managed_open_binding(chain_.front().request_payload);
            const auto &data = source.snapshot->data();
            if (!original || data.normalization.scale != original->broker_volume.scale ||
                data.normalization.step_units != original->broker_volume.step_units ||
                static_cast<std::uint32_t>(data.account.margin_mode) != original->account_margin_mode ||
                static_cast<std::uint32_t>(data.account.trade_mode) != original->account_trade_mode)
                return;
        }
        const auto factory = CanonicalManagedOpenRequest::create(key, intent, *source.snapshot,
                                                                  lease_, close, cancel);
        if (!factory.request) {
            result = snapshot(Status::invalid_intent);
            return;
        }
        const auto &binding = factory.request->binding();
        if (!manager_->loop_.intent_admission(key, cancel ? &binding : nullptr).accepted())
            return;
        const auto created = persist_typed_managed_open_request(store_, *factory.request, lease_);
        if (!created.accepted() || !created.record)
            return;
        const auto prepared = manager_->prepare_created(*created.record,
            make_descriptor(key, coordinator_.capture_baseline(), window, binding));
        if (prepared.status != Step::prepared || !prepared.record)
            return;
        snapshot(Status::prepared);
        result = submit(*prepared.record);
    });
    return held ? result : snapshot(Status::unavailable);
}

SessionSnapshot ManagedSession::submit(const OperationRecord &prepared) {
#if defined(MT5BRIDGE_INTERNAL_TESTING)
    if (after_prepare)
        after_prepare(lease_);
#endif
    const auto binding = dispatch::decode_typed_managed_open_binding(prepared.request_payload);
    if (!binding || !manager_->loop_.ready())
        return snapshot(Status::blocked);
    try {
        const auto first = coordinator_.refresh(manager_->collection_);
        const auto second = coordinator_.refresh(manager_->collection_);
        if (!first.sample || !second.sample)
            return snapshot(Status::blocked);
        if (binding->close) {
            const auto checked = ownership_.inspect(chain_, second.sample->batch());
            if (!checked || !(*checked == *binding->close))
                return snapshot(Status::conflict);
        }
        if (binding->cancel) {
            const auto &batch = second.sample->batch();
            const auto checked = ownership_.inspect(chain_, batch);
            if (!checked || checked->identifier != binding->cancel->identifier ||
                checked->ticket != binding->cancel->position_ticket || checked->remaining != binding->cancel->open ||
                !dispatch::matches_return_source(*binding, chain_.back()) ||
                dispatch::managed_order_evidence(chain_.back(), batch, checked->identifier,
                                                 binding->cancel->executed) !=
                    dispatch::ManagedOrderEvidence::active)
                return snapshot(Status::conflict);
        }
        EnvironmentConsistencyRequest scope;
        scope.history_orders_window = manager_->collection_.history_orders_window;
        scope.history_deals_window = manager_->collection_.history_deals_window;
        const auto consistency = EnvironmentConsistencyPolicy::evaluate(
            {*first.sample, *second.sample}, scope);
        if (!consistency.consistent() || !consistency.proof)
            return snapshot(Status::blocked);
        const auto rebased = journal_.rebase_pre_dispatch_descriptor(
            prepared.key, coordinator_.capture_baseline());
        if (!rebased.accepted() || !rebased.record)
            return snapshot(Status::blocked);

        // These helpers take the lane themselves. Only enter the send scope afterwards.
        const auto fresh = collect_managed_open_capabilities(account_, binding->symbol, lease_);
        if (!fresh.snapshot || revalidate_typed_managed_open_record(*rebased.record,
                *fresh.snapshot, lease_) != TypedManagedOpenRequestStatus::pre_dispatch_match)
            return snapshot(Status::blocked);

        DispatchAdmissionRequest admission;
        admission.current_account = account_;
        admission.environment_proof = consistency.proof;
        dispatch::PrivateTradeManagerResult result;
#if defined(MT5BRIDGE_INTERNAL_TESTING)
        execution_trace = {};
#endif
        const bool dispatched = runtime_.with_dispatch(*rebased.record, *fresh.snapshot, lease_, [&] {
            result = manager_->execute_pending(admission, &*rebased.record);
        });
#if defined(MT5BRIDGE_INTERNAL_TESTING)
        if (WindowsSingleWriterLeaseTestAccess::after_commit) {
            execution_trace.report();
            std::fprintf(stderr, "manager=%d owner=%d admission_error=%d backend=%d\n",
                         static_cast<int>(result.status), result.owner ? static_cast<int>(result.owner->status) : -1,
                         result.owner && result.owner->status == Step::admission_rejected
                             ? static_cast<int>(result.owner->admission_status) : -1,
                         result.owner ? static_cast<int>(result.owner->execution_status) : -1);
        }
#endif
        if (!dispatched || !result.owner)
            return snapshot(Status::blocked);
        snapshot_.retcode = result.owner->retcode;
        const auto &record = result.owner->record;
        if (!record || !journal_at_least_dispatching(record->journal_state))
            return snapshot(Status::blocked);
        if (record->operation_state == OperationState::rejected)
            return snapshot(Status::rejected);
        return snapshot(Status::reconciling);
    } catch (const std::exception &) {
        const auto latest = journal_.find(prepared.key);
        return snapshot(latest && journal_at_least_dispatching(latest->journal_state)
                            ? Status::reconciling : Status::blocked);
    }
}

SessionSnapshot ManagedSession::observe() {
    // Historical replay projects a waiting receipt without binding its manager
    // when the pre-read CAS fails. Retry the full replay on the next worker tick.
    if (!manager_ && snapshot_.status == Status::reconciling && !incomplete_read_)
        recover();
    else if (snapshot_.operation == OperationKind::cancel && snapshot_.pending &&
        (snapshot_.status == Status::blocked || snapshot_.status == Status::rejected ||
         snapshot_.status == Status::reconciling))
        recover();
    return observe_current();
}

void ManagedSession::dispute_zero(const OperationRecord &record) {
    incomplete_read_ = true;
    auto &view = dispute_.emplace();
    view.status = Status::conflict;
    view.trade_id = record.key.trade_id;
    view.operation_id = record.key.operation_id;
    view.operation = OperationKind::open;
    view.domain = dispatch::ManagedQuantityDomain::nanolots;
    view.requested = record.reconciliation_descriptor->requested_volume;
    view.order_ticket = record.reconciliation_bindings.front().broker_ticket;
    view.barrier_reached = true;
    view.retcode = runtime_.receipt_code(record).value_or(0);
}

bool ManagedSession::release_zero_guard() {
    if (!zero_guard_)
        return true;
    auto clean = *zero_guard_->order_first;
    clean.observing = false;
    if (!manager_ || !publish_observation(*zero_guard_, std::move(clean))) {
        if (!dispute_)
            dispute_zero(*zero_guard_);
        return false;
    }
    zero_guard_.reset();
    return true;
}

ObservationBatch ManagedSession::collect(const ObservationCollectionRequest &request) {
    if (zeros_.empty())
        return runtime_.collect(request);
    // One account-wide read fence, not one write per historical TradeId.
    // The sole reader may release it only after screening the complete batch.
    if (dispute_ || !manager_ || !manager_->loop_.ready() || runtime_.observation_account() != account_)
        throw std::runtime_error("cannot guard historical OPEN observations");
    if (!zero_guard_) {
        auto anchor = journal_.find(zeros_.begin()->second);
        if (!anchor || !anchor->order_first || !anchor->order_first->terminal_empty() ||
            anchor->order_first->disputed_zero())
            throw std::runtime_error("invalid historical OPEN receipt");
        auto guard = *anchor->order_first;
        guard.observing = true;
        if (!publish_observation(*anchor, guard))
            return {}; // No broker read. Reject this sample; waiting replay can retry.
        ++anchor->revision;
        anchor->order_first = std::move(guard);
        zero_guard_ = std::move(anchor);
    }
    ObservationBatch batch;
    try {
        batch = runtime_.collect(request);
    } catch (...) {
        // The provider did not return an account observation.
        release_zero_guard();
        throw;
    }
    try {
        for (const auto &deal : batch.history_deals) {
            const auto prior = zeros_.find(deal.order_ticket);
            if (prior == zeros_.end())
                continue;
            const auto record = journal_.find(prior->second);
            if (!record || !record->order_first)
                throw std::runtime_error("missing historical OPEN receipt");
            const auto veto = dispatch::observe_opening_order(*record, batch, history_now(),
                                                              dispatch::OpeningRead::witnesses_only);
            if (!veto)
                continue;
            dispute_zero(*record);
#if defined(MT5BRIDGE_INTERNAL_TESTING)
            if (after_order_read)
                after_order_read(lease_);
#endif
            if (publish_observation(*record, *veto) && record->key != zero_guard_->key)
                release_zero_guard();
            throw std::runtime_error("execution contradicts terminal OPEN");
        }
        // Idle waiting polls share a fence. Close it before another consumer
        // or a new execution can advance the active chain.
        if (!(observing_ && snapshot_.trade_id == observing_->trade_id && batch.history_deals.empty()) &&
            !release_zero_guard())
            throw std::runtime_error("incomplete historical OPEN observation");
        return batch;
    } catch (...) {
        if (!dispute_)
            dispute_zero(*zero_guard_);
        throw;
    }
}

bool ManagedSession::publish_observation(OperationRecord record, OpeningObservation next) {
    if (!record.order_first || record.key.account != account_ || store_.directory() != lease_.directory() ||
        record.revision == (std::numeric_limits<std::uint64_t>::max)())
        return false;
    bool committed = false;
    return manager_->loop_.with_dispatch_capability([&] {
        const auto &key = record.key;
        // A terminal fence can only veto an existing receipt. A waiting
        // operation must not settle against another operation's order.
        const bool terminal = record.order_first->terminal_empty();
        if (!terminal) {
            const auto scan = store_.scan();
            if (scan.status != StoreScanStatus::complete)
                return;
            for (const auto &other : scan.records) {
                if (other.key.account == key.account && other.key != key &&
                    other.operation_kind != OperationKind::cancel &&
                    !other.reconciliation_bindings.empty() &&
                    other.reconciliation_bindings.front() == record.reconciliation_bindings.front())
                    return;
            }
        }
        const auto prior = record.revision++;
        if (next.terminal_empty())
            record.operation_state = next.kind == OpeningObservationKind::expired
                ? OperationState::expired : OperationState::cancelled;
        record.order_first = std::move(next);
        committed = store_.commit_record(record, prior, true) == StoreCommitStatus::committed &&
                    (terminal ? journal_.recover(key).accepted() : journal_.recover_all().accepted());
    }) && committed;
}

bool ManagedSession::guard_order_first(const OperationRecord &record) {
    if (incomplete_read_ || !record.order_first ||
        record.order_first->kind != OpeningObservationKind::waiting ||
        record.key.account != account_ || store_.directory() != lease_.directory() ||
        !manager_->loop_.ready() || !runtime_.receipt_code(record))
        return false;
    const auto binding = dispatch::decode_typed_managed_open_binding(record.request_payload);
    if (!binding || binding->source_directory != store_.directory().u8string() || !bound_window(record))
        return false;
    const auto &key = record.key;
    if (!record.order_first->observing) {
        if (runtime_.observation_account() != account_)
            return false;
        bool ready = false;
        if (!manager_->loop_.with_dispatch_capability([&] {
                if (record.operation_state != OperationState::reconciling &&
                    !journal_.transition_operation(key, OperationState::reconciling).accepted())
                    return;
                ready = record.journal_state == JournalState::reconciling ||
                        journal_.transition_journal(key, JournalState::reconciling).accepted();
            }) || !ready)
            return false;
        const auto current = journal_.find(key);
        if (!current || !current->order_first)
            return false;
        auto guard = *current->order_first;
        guard.observing = true;
        if (!publish_observation(*current, std::move(guard)))
            return false;
        observing_ = key;
    }
    return true;
}

std::optional<ObservationSample> ManagedSession::read_history(
    ObservationCollectionRequest collection, const OperationRecord *pending,
    dispatch::OpeningRead purpose) {
    if (!pending)
        return coordinator_.refresh(collection).sample;
    // B3 requires coverage at the first revision containing the deal, even
    // after a restart between a positive receipt and settlement. Widen only
    // the query, never the descriptor or the authority of historical replay.
    const auto window = bound_window(*pending);
    if (!window)
        return std::nullopt;
    auto &from = collection.history_deals_window.value().from_msc;
    from = (std::min)(from, window->from_msc);
    extend_history(collection, window->to_msc);
    if (pending->order_first->kind != OpeningObservationKind::waiting)
        return coordinator_.refresh(collection).sample;
    const auto &waiting = pending->key;
    auto current = journal_.find(waiting);
    if (!current || !guard_order_first(*current))
        return std::nullopt;
    current = journal_.find(waiting);
    if (!current || !current->order_first || !current->order_first->observing)
        return std::nullopt;

    auto fresh = coordinator_.refresh(collection);
    if (!fresh.sample || !fresh.apply.accepted() ||
        fresh.sample->graph_instance_id() != coordinator_.graph().instance_id() ||
        fresh.sample->graph_revision() != coordinator_.graph().revision())
        return std::nullopt;
    // From acceptance until publication, even an exception must leave the
    // guard on disk. A rejected provider batch was never an observation.
    incomplete_read_ = true;
#if defined(MT5BRIDGE_INTERNAL_TESTING)
    if (after_order_read)
        after_order_read(lease_);
#endif
    const auto next = dispatch::observe_opening_order(*current, fresh.sample->batch(), history_now(), purpose);
    // An inherited marker is not a negative observation. It can only be
    // resolved by positive evidence, never by an empty history.
    if (next && (!next->terminal_empty() || (observing_ && *observing_ == waiting))) {
        if (!release_zero_guard() || !publish_observation(*current, *next))
            return std::nullopt;
        if (next->kind != OpeningObservationKind::waiting)
            observing_.reset();
    }
    incomplete_read_ = false;
    return std::move(fresh.sample);
}

SessionSnapshot ManagedSession::observe_current() {
    if (!manager_ || (snapshot_.status != Status::reconciling && snapshot_.status != Status::partial))
        return snapshot_;
    const auto record = journal_.find({account_, snapshot_.trade_id, snapshot_.operation_id});
    if (!record || !record->reconciliation_descriptor)
        return snapshot(Status::recovery_failed);
    if (record->remainder_final)
        return snapshot_;
    if (record->reconciliation_bindings.empty() && record->operation_kind != OperationKind::cancel)
        return snapshot(Status::reconciling);
    try {
        if (record->order_first || record->operation_kind == OperationKind::cancel ||
            record->reconciliation_descriptor->predicates.front().kind ==
                ReconciliationPredicateKind::broker_order_present)
            extend_history(manager_->collection_, history_now());
        if (record->order_first && record->order_first->kind == OpeningObservationKind::waiting) {
            if (!read_history(manager_->collection_, &*record, dispatch::OpeningRead::resolve))
                return snapshot(Status::reconciling);
            const auto resolved = journal_.find(record->key);
            if (!resolved || !resolved->order_first)
                return snapshot(Status::recovery_failed);
            if (resolved->order_first->kind == OpeningObservationKind::waiting)
                return snapshot(Status::reconciling);
            if (resolved->order_first->terminal_empty())
                return snapshot(Status::cancelled);
        }
        const auto result = manager_->reconcile();
        if (!result.owner)
            return snapshot(Status::conflict);
        switch (result.owner->status) {
        case Step::completed:
            if (record->operation_kind == OperationKind::cancel)
                return snapshot(Status::cancelled);
            return snapshot(manager_->state() && manager_->state()->close_obligation.satisfied
                                ? Status::closed : Status::filled);
        case Step::partially_filled: return snapshot(Status::partial);
        case Step::awaiting_reconciliation: return snapshot_;
        default: return snapshot(Status::conflict);
        }
    } catch (const std::exception &) {
        return snapshot(Status::reconciling);
    }
}

} // namespace mt5bridge::trade
