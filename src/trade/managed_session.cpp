/// \file managed_session.cpp
/// \brief Coordinates sealed intent, one-shot execution and observation-only restart.

#include "managed_session.hpp"
#if defined(MT5BRIDGE_INTERNAL_TESTING)
#include "file_journal_store_test_support.hpp"
#endif

#include <algorithm>
#include <chrono>
#include <utility>

namespace mt5bridge::trade {
namespace {

using State = managed_trade::ManagedTradeState;
using Status = SessionStatus;
using Applied = managed_trade::MutationStatus;
using Step = dispatch::OwnerStepStatus;

/// \brief Bound one operation's evidence window; expired windows cannot admit new sends.
ObservationWindow current_window() {
    using namespace std::chrono;
    const auto now = duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
    constexpr std::int64_t day = 86400000;
    return {now - day, now + day};
}

/// \brief The broker must bind both tickets; symbol, magic or timing alone never suffice.
ReconciliationDescriptor make_descriptor(
    const OperationKey &key, const ReconciliationBaseline &baseline,
    ObservationWindow window, std::uint64_t volume) {
    const auto present = [&](ReconciliationPredicateKind kind, std::uint64_t correlation) {
        return expect_reconciliation_transition(kind, std::nullopt, false,
            ReconciliationTransition::absent_to_present, correlation, window);
    };
    return {key.account, baseline,
            {present(ReconciliationPredicateKind::history_order_present, 1),
             present(ReconciliationPredicateKind::history_deal_present, 2)},
            OperationState::filled, key.trade_id, key.operation_id, volume};
}

/// \brief Require one complete order/deal window and stable correlation identifiers.
std::optional<ObservationWindow> bound_window(const OperationRecord &record) {
    if (!record.reconciliation_descriptor)
        return std::nullopt;
    const auto &descriptor = *record.reconciliation_descriptor;
    const auto &predicates = descriptor.predicates;
    if (!descriptor.valid() || descriptor.settled_state != OperationState::filled ||
        predicates.size() != 2 || !predicates.front().history_window ||
        predicates[0].kind != ReconciliationPredicateKind::history_order_present ||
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
      journal_(store_), coordinator_(runtime_, account_),
      admission_(journal_, coordinator_.graph(), {}) {}

ManagedSession::~ManagedSession() = default;

#if defined(MT5BRIDGE_INTERNAL_TESTING)
void ManagedSession::observe_commits(void (*hook)(const OperationRecord &)) {
    WindowsSingleWriterLeaseTestAccess::after_commit = hook;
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
    return manager_->loop_.start().ready() && manager_->bind_session_state(state);
}

SessionSnapshot ManagedSession::snapshot(SessionStatus status) {
    snapshot_.status = status;
    const auto *state = manager_ ? manager_->state() : nullptr;
    if (state && state->slice.operation_id != 0) {
        snapshot_.trade_id = state->trade_id.value;
        snapshot_.operation_id = state->slice.operation_id;
        snapshot_.requested = state->slice.requested_volume;
        snapshot_.executed = state->slice.result_volume;
        snapshot_.open = state->open_volume;
        snapshot_.pending = state->pending_remainder_volume;
        const auto record = journal_.find({account_, snapshot_.trade_id, snapshot_.operation_id});
        snapshot_.barrier_reached = record && journal_at_least_dispatching(record->journal_state);
    }
    return snapshot_;
}

SessionSnapshot ManagedSession::recover() {
    snapshot_ = {};
    manager_.reset();
    if (!store_.ready() || !lease_.ready() || !runtime_.generation_)
        return snapshot(Status::unavailable);
    auto recovery = journal_.recover_all();
    if (!recovery.accepted())
        return snapshot(Status::recovery_failed);
    const OperationRecord *active = nullptr;
    for (const auto &record : recovery.records()) {
        if (record.key.account != account_)
            continue;
        if (record.request_encoding != RequestPayloadEncoding::typed_managed_open ||
            record.key.operation_id != 1 || !dispatch::typed_managed_open_record_valid(record))
            return snapshot(Status::conflict);
        if (record.operation_state == OperationState::rejected && !record.result_payload.empty())
            continue;
        if (active)
            return snapshot(Status::conflict);
        active = &record;
    }
    if (!active)
        return snapshot(Status::idle);
    const auto &record = *active;
    snapshot_.trade_id = record.key.trade_id;
    snapshot_.operation_id = record.key.operation_id;
    snapshot_.barrier_reached = journal_at_least_dispatching(record.journal_state);
    const auto binding = dispatch::decode_typed_managed_open_binding(record.request_payload);
    if (!binding || binding->source_directory != store_.directory().u8string())
        return snapshot(Status::conflict);
    snapshot_.requested = binding->logical_volume;
    snapshot_.domain = binding->quantity_domain;
    // A restart never reuses a process-local sealed command, even before the barrier.
    if (!snapshot_.barrier_reached)
        return snapshot(Status::blocked);
    const auto window = bound_window(record);
    State state;
    if (!window || !State::initialize(&state, {record.key.trade_id},
            binding->logical_volume, binding->logical_volume, 128) ||
        state.start_open_slice(binding->logical_volume) != Applied::applied ||
        state.enter_submitting() != Applied::applied)
        return snapshot(Status::recovery_failed);
    auto status = Status::reconciling;
    if (record.settled_volume != 0) {
        const auto full = record.settled_volume == binding->logical_volume;
        if (record.operation_state != (full ? OperationState::filled : OperationState::partially_filled) ||
            record.reconciliation_bindings.size() != 2 || record.result_payload.empty() ||
            state.record_fill(record.settled_volume) != Applied::applied ||
            state.reconcile() != Applied::applied)
            return snapshot(Status::recovery_failed);
        status = full ? Status::filled : Status::partial;
        if (record.remainder_final)
            state.pending_remainder_volume = 0;
    } else if (record.operation_state == OperationState::ambiguous) {
        status = Status::conflict;
    }
    return snapshot(bind(state, *window) ? status : Status::recovery_failed);
}

SessionSnapshot ManagedSession::open(
    std::uint64_t trade_id, const dispatch::TypedManagedOpenIntent &intent) {
    const auto previous = recover();
    if (previous.status != Status::idle)
        return previous;
    const OperationKey key{account_, trade_id, 1};
    State initial;
    const auto window = current_window();
    if (intent.account != account_ || !key.valid() ||
        !State::initialize(&initial, {trade_id}, intent.logical_volume, intent.logical_volume, 128))
        return snapshot(Status::invalid_intent);
    if (!bind(initial, window))
        return snapshot(Status::unavailable);
    snapshot_.domain = intent.quantity_domain;
    SessionSnapshot result{};
    const bool held = manager_->loop_.with_dispatch_capability([&] {
        result = snapshot(Status::blocked);
        if (manager_->loop_.intent_admission(key).status !=
                dispatch::PrivateOwnerLoopIntentStatus::accepted)
            return;
        const auto source = collect_managed_open_capabilities(account_, intent.symbol, lease_);
        if (!source.snapshot || source.snapshot->runtime_generation() != runtime_.generation_)
            return;
        const auto factory = make_typed_managed_open_request(key, intent, *source.snapshot, lease_);
        if (!factory.request) {
            result = snapshot(Status::invalid_intent);
            return;
        }
        const auto created = persist_typed_managed_open_request(store_, *factory.request, lease_);
        if (!created.accepted() || !created.record)
            return;
        const auto prepared = manager_->prepare_created(*created.record,
            make_descriptor(key, coordinator_.capture_baseline(), window, intent.logical_volume));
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
        if (!runtime_.with_dispatch(*rebased.record, *fresh.snapshot, lease_, [&] {
                result = manager_->execute_pending(admission, &*rebased.record);
            }) || !result.owner)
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
    if (!manager_ || (snapshot_.status != Status::reconciling && snapshot_.status != Status::partial))
        return snapshot_;
    const auto record = journal_.find({account_, snapshot_.trade_id, snapshot_.operation_id});
    if (!record || !record->reconciliation_descriptor)
        return snapshot(Status::recovery_failed);
    if (record->remainder_final)
        return snapshot_;
    if (record->reconciliation_bindings.empty())
        return snapshot(Status::reconciling);
    try {
        const auto result = manager_->reconcile();
        if (!result.owner)
            return snapshot(Status::conflict);
        switch (result.owner->status) {
        case Step::completed: return snapshot(Status::filled);
        case Step::partially_filled: return snapshot(Status::partial);
        case Step::awaiting_reconciliation: return snapshot_;
        default: return snapshot(Status::conflict);
        }
    } catch (const std::exception &) {
        return snapshot(Status::reconciling);
    }
}

} // namespace mt5bridge::trade
