/// \file private_trade_manager.cpp
/// \brief Implements the bounded private OPEN manager composition.

#include "private_trade_manager.hpp"
#include "typed_managed_open_binding.hpp"

#include <utility>

namespace mt5bridge::dispatch {

PrivateTradeManager::PrivateTradeManager(
    managed_trade::ManagedTradeState initial, AccountKey account,
    OperationJournal &journal, DispatchAdmissionBarrier &admission,
    runtime::OneShotDispatchBackend &backend,
    runtime::CurrentAccountProbe &account_probe, const SingleWriterLease &lease,
    runtime::DispatchTransport &transport, ObservationCoordinator &coordinator,
    ObservationCollectionRequest collection)
    : initial_(std::move(initial)), account_(std::move(account)), journal_(journal),
      admission_(admission), backend_(backend), account_probe_(account_probe),
      lease_(lease), transport_(transport), coordinator_(coordinator),
      collection_(std::move(collection)), loop_(journal_, account_, lease_) {}

PrivateTradeManagerResult PrivateTradeManager::start() {
    owner_.reset();
    const auto startup = loop_.start();
    if (!startup.ready())
        return {startup.status == PrivateOwnerLoopStartupStatus::lease_unavailable
                    ? PrivateTradeManagerStatus::lease_lost
                    : PrivateTradeManagerStatus::recovery_failed, std::nullopt};
    if (!initial_.valid() || !account_.valid() ||
        initial_.slice.operation_id != 0 || initial_.plan.slice_count != 0 ||
        initial_.open_volume != 0 || initial_.pending_remainder_volume != 0 ||
        initial_.slice.state != managed_trade::OperationState::idle)
        return {PrivateTradeManagerStatus::invalid_state, std::nullopt};

    const auto recovery = journal_.recover_all();
    if (!recovery.accepted() || !loop_.ready())
        return {PrivateTradeManagerStatus::recovery_failed, std::nullopt};

    const OperationRecord *own_record = nullptr;
    for (const auto &record : recovery.records()) {
        if (record.key.account == account_ &&
            record.key.trade_id == initial_.trade_id.value) {
            if (own_record)
                return {PrivateTradeManagerStatus::recovery_failed, std::nullopt};
            own_record = &record;
        }
    }
    auto restored = initial_;
    if (own_record) {
        if (own_record->request_encoding != RequestPayloadEncoding::opaque)
            return {PrivateTradeManagerStatus::recovery_failed, std::nullopt};
        if (own_record->key.operation_id != 1 || !own_record->valid() ||
            own_record->operation_kind != OperationKind::open ||
            own_record->settlement_mode != ManagedSettlementMode::legacy ||
            !own_record->reconciliation_descriptor ||
            own_record->reconciliation_descriptor->requested_volume == 0)
            return {PrivateTradeManagerStatus::recovery_failed, std::nullopt};
        if (own_record->journal_state == JournalState::dispatch_intent_persisted &&
            own_record->operation_state == OperationState::prechecking) {
            const auto requested =
                own_record->reconciliation_descriptor->requested_volume;
            if (!own_record->result_payload.empty() ||
                !own_record->reconciliation_bindings.empty() ||
                own_record->settled_volume != 0 || own_record->fencing_token != 0 ||
                own_record->reconciliation_descriptor->account != account_ ||
                restored.start_open_slice(requested) !=
                    managed_trade::MutationStatus::applied ||
                !restored.valid())
                return {PrivateTradeManagerStatus::recovery_failed, std::nullopt};

            const auto fresh_baseline = coordinator_.capture_baseline();
            if (!fresh_baseline.valid() ||
                journal_.rebase_pre_dispatch_descriptor(
                    own_record->key, fresh_baseline)
                        .status != JournalMutationStatus::accepted)
                return {PrivateTradeManagerStatus::recovery_failed, std::nullopt};
        } else {
            auto pending = ManagedTradeOwner::recover_pending_open(initial_, account_,
                                                                    recovery);
            if (pending) {
                restored = std::move(*pending);
            } else {
                auto settled = ManagedTradeOwner::recover_settled_open(
                    initial_, account_, recovery);
                if (!settled)
                    return {PrivateTradeManagerStatus::recovery_failed, std::nullopt};
                restored = std::move(*settled);
            }
        }
    }
    if (!bind_session_state(std::move(restored)))
        return {PrivateTradeManagerStatus::recovery_failed, std::nullopt};
    return {PrivateTradeManagerStatus::ready, std::nullopt};
}

bool PrivateTradeManager::bind_session_state(managed_trade::ManagedTradeState restored,
                                              ManagedOwnership *ownership) {
    if (!restored.valid() || !loop_.ready() ||
        restored.trade_id.value != initial_.trade_id.value)
        return false;
    owner_ = std::make_unique<ManagedTradeOwner>(
        std::move(restored), account_, journal_, admission_, backend_, account_probe_,
        lease_, transport_);
    owner_->ownership_ = ownership;
    return true;
}

OwnerStepResult PrivateTradeManager::prepare_created(
    const OperationRecord &created, ReconciliationDescriptor descriptor) {
    if (!owner_ || !loop_.ready() || !descriptor.valid() ||
        created.request_encoding == RequestPayloadEncoding::opaque ||
        !typed_managed_open_record_valid(created) ||
        created.key.account != account_ || created.key.trade_id != initial_.trade_id.value ||
        descriptor.account != account_ || descriptor.trade_id != created.key.trade_id ||
        descriptor.operation_id != created.key.operation_id ||
        !journal_.recover(created.key).accepted())
        return {};
    const auto pending = journal_.find(created.key);
    auto candidate = owner_->state();
    if (!pending || pending->revision != 1 || pending->revision != created.revision ||
        pending->request_encoding != created.request_encoding ||
        pending->request_payload != created.request_payload)
        return {};
    if (created.operation_kind == OperationKind::cancel) {
        const auto removal = decode_typed_managed_open_binding(created.request_payload);
        const auto parent = journal_.find({account_, created.key.trade_id, created.key.operation_id - 1});
        if (!parent || !removal || !matches_return_source(*removal, *parent) ||
            parent->remainder_final || parent->operation_state != OperationState::partially_filled ||
            candidate.start_cancel() != managed_trade::MutationStatus::applied ||
            candidate.slice.requested_volume != descriptor.requested_volume)
            return {};
    } else if (created.operation_kind == OperationKind::close) {
        if (!ManagedTradeOwner::start_close(candidate, descriptor.requested_volume))
            return {};
    } else if (candidate.start_open_slice(descriptor.requested_volume) !=
               managed_trade::MutationStatus::applied) {
        return {};
    }
    if (candidate.slice.operation_id != created.key.operation_id)
        return {};
    return owner_->finish_preparation(std::move(candidate), std::move(descriptor));
}

PrivateTradeManagerResult PrivateTradeManager::prepare_open(
    managed_trade::Volume volume, ManagedTradeIntent intent) {
    if (!owner_)
        return {PrivateTradeManagerStatus::stopped, std::nullopt};
    if (!loop_.ready())
        return {PrivateTradeManagerStatus::lease_lost, std::nullopt};
    const auto &current = owner_->state();
    if (current.slice.operation_id != 0)
        return {PrivateTradeManagerStatus::invalid_state, std::nullopt};
    const OperationKey key{account_, current.trade_id.value,
                           current.slice.operation_id + 1};
    std::optional<PrivateTradeManagerResult> result;
    const bool fenced = loop_.with_dispatch_capability([&] {
        const auto admission = loop_.intent_admission(key);
        if (admission.status != PrivateOwnerLoopIntentStatus::accepted) {
            result = {admission.status == PrivateOwnerLoopIntentStatus::not_ready
                          ? PrivateTradeManagerStatus::lease_lost
                          : PrivateTradeManagerStatus::blocked,
                      std::nullopt};
            return;
        }
        result = {PrivateTradeManagerStatus::owner_result,
                  owner_->prepare_open(volume, std::move(intent))};
    });
    if (!fenced)
        return {PrivateTradeManagerStatus::lease_lost, std::nullopt};
    return result.value_or(
        PrivateTradeManagerResult{PrivateTradeManagerStatus::lease_lost, std::nullopt});
}

PrivateTradeManagerResult PrivateTradeManager::check_action(
    const OperationKey &key, PrivateOwnerLoopStepStatus required) {
    if (!owner_)
        return {PrivateTradeManagerStatus::stopped, std::nullopt};
    const auto action = loop_.step();
    if (action.status == PrivateOwnerLoopStepStatus::lease_lost)
        return {PrivateTradeManagerStatus::lease_lost, std::nullopt};
    if (action.status == PrivateOwnerLoopStepStatus::startup_required)
        return {PrivateTradeManagerStatus::stopped, std::nullopt};
    if (action.status == PrivateOwnerLoopStepStatus::recovery_failed)
        return {PrivateTradeManagerStatus::recovery_failed, std::nullopt};
    if (!action.operation)
        return {PrivateTradeManagerStatus::blocked, std::nullopt};
    const auto &selected = action.operation->record;
    if (selected.key == key && action.status == required)
        return {PrivateTradeManagerStatus::ready, std::nullopt};
    // Both sides of the REMOVE barrier may own the loop slot. Only the
    // already-dispatched DEAL can be observed through that slot.
    if (required != PrivateOwnerLoopStepStatus::reconcile_only ||
        (action.status != PrivateOwnerLoopStepStatus::reconcile_only &&
         action.status != PrivateOwnerLoopStepStatus::resume_pre_dispatch) ||
        selected.request_encoding != RequestPayloadEncoding::typed_managed_cancel)
        return {PrivateTradeManagerStatus::blocked, std::nullopt};
    const auto removal = decode_typed_managed_open_binding(selected.request_payload);
    const auto parent = journal_.find(key);
    if (!removal || !parent || parent->operation_state != OperationState::partially_filled ||
        parent->remainder_final || !matches_return_source(*removal, *parent))
        return {PrivateTradeManagerStatus::blocked, std::nullopt};
    return {PrivateTradeManagerStatus::ready, std::nullopt};
}

PrivateTradeManagerResult PrivateTradeManager::execute_pending(
    const DispatchAdmissionRequest &request) {
    return execute_pending(request, nullptr);
}

PrivateTradeManagerResult PrivateTradeManager::execute_pending(
    const DispatchAdmissionRequest &request, const OperationRecord *checked) {
    if (!owner_)
        return {PrivateTradeManagerStatus::stopped, std::nullopt};
    std::optional<PrivateTradeManagerResult> result;
    const bool fenced = loop_.with_dispatch_capability([&] {
        const auto &state = owner_->state();
        const OperationKey key{account_, state.trade_id.value,
                               state.slice.operation_id};
        const auto eligible = loop_.dispatch_eligibility(key);
        if (!eligible.accepted()) {
            result = {eligible.status == PrivateOwnerLoopDispatchStatus::not_ready
                          ? PrivateTradeManagerStatus::lease_lost
                          : PrivateTradeManagerStatus::blocked,
                      std::nullopt};
            return;
        }
        const auto check = check_action(
            key, PrivateOwnerLoopStepStatus::resume_pre_dispatch);
        if (check.status != PrivateTradeManagerStatus::ready) {
            result = check;
            return;
        }
        if (checked) {
            const auto pending = journal_.find(key);
            if (!pending || checked->key != key || checked->revision != pending->revision ||
                checked->request_encoding == RequestPayloadEncoding::opaque ||
                !typed_managed_open_payload_cas_compatible(*checked, *pending)) {
                result = {PrivateTradeManagerStatus::blocked, std::nullopt};
                return;
            }
        }
        result = {PrivateTradeManagerStatus::owner_result,
                  checked ? owner_->dispatch_prepared(request) : owner_->execute_pending(request)};
    });
    if (!fenced)
        return {PrivateTradeManagerStatus::lease_lost, std::nullopt};
    return result.value_or(
        PrivateTradeManagerResult{PrivateTradeManagerStatus::lease_lost, std::nullopt});
}

PrivateTradeManagerResult PrivateTradeManager::reconcile(bool trade_event_gap,
                                                          bool deadline_expired) {
    if (!owner_)
        return {PrivateTradeManagerStatus::stopped, std::nullopt};
    const auto &state = owner_->state();
    const OperationKey key{account_, state.trade_id.value,
                           state.slice.operation_id};
    const auto check = check_action(key, PrivateOwnerLoopStepStatus::reconcile_only);
    if (check.status != PrivateTradeManagerStatus::ready)
        return check;
    OperationReconciliationWorker worker(journal_, key, coordinator_, collection_);
    if (state.slice.kind == managed_trade::OperationKind::cancel)
        return {PrivateTradeManagerStatus::owner_result,
                owner_->settle_cancel_reconciliation(worker, trade_event_gap, deadline_expired)};
    if (state.slice.kind == managed_trade::OperationKind::close)
        return {PrivateTradeManagerStatus::owner_result,
                owner_->settle_close_reconciliation(worker, trade_event_gap, deadline_expired)};
    if (state.slice.kind != managed_trade::OperationKind::open)
        return {PrivateTradeManagerStatus::invalid_state, std::nullopt};
    if (state.slice.state == managed_trade::OperationState::partially_filled)
        return {PrivateTradeManagerStatus::owner_result,
                owner_->settle_pending_remainder(worker, trade_event_gap,
                                                  deadline_expired)};
    if (state.slice.state != managed_trade::OperationState::submitting)
        return {PrivateTradeManagerStatus::invalid_state, std::nullopt};
    return {PrivateTradeManagerStatus::owner_result,
            owner_->settle_reconciliation(worker, trade_event_gap, deadline_expired)};
}

const managed_trade::ManagedTradeState *PrivateTradeManager::state() const {
    return owner_ && loop_.ready() ? &owner_->state() : nullptr;
}

void PrivateTradeManager::shutdown() { owner_.reset(); }

} // namespace mt5bridge::dispatch
