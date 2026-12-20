/// \file typed_managed_open_request.cpp
/// \brief Joins authentic source to canonical durable intent without dispatching.

#include "typed_managed_open_request.hpp"
#include "managed_quantity.hpp"

namespace mt5bridge::trade {
namespace {

using Status = TypedManagedOpenRequestStatus;
using Binding = dispatch::TypedManagedOpenBinding;

/// \brief Requires a matching isolated book on both collection passes.
bool book_matches(const ManagedOpenCapabilitySnapshot &source,
                  const std::optional<dispatch::ManagedPositionTarget> &close,
                  const std::optional<dispatch::ManagedRemainderTarget> &cancel,
                  std::uint32_t side, std::uint64_t quantity) {
    const auto &data = source.data();
    if (cancel) {
        const auto normalized = [&](std::uint64_t volume) {
            return dispatch::managed_broker_volume(
                dispatch::ManagedQuantityDomain::nanolots, volume, data.normalization);
        };
        if (quantity <= cancel->executed)
            return false;
        const auto open = normalized(cancel->open);
        const auto rest = normalized(quantity - cancel->executed);
        return !close && open && rest && data.symbol_order_count == 1 && data.symbol_position_count == 1 &&
               data.position_identifier == cancel->identifier && data.position_ticket == cancel->position_ticket &&
               data.position_units == open->units && data.position_side == (cancel->reducing ? 1U - side : side) &&
               data.remainder_order == cancel->order && data.remainder_identifier == cancel->identifier &&
               data.remainder_side == side && data.remainder_units == rest->units;
    }
    if (!close)
        return !source.blocks_unencumbered_open();
    const auto expected = dispatch::managed_broker_volume(
        dispatch::ManagedQuantityDomain::nanolots, close->remaining, data.normalization);
    return expected && data.symbol_order_count == 0 && data.symbol_position_count == 1 &&
           data.position_identifier == close->identifier && data.position_ticket == close->ticket &&
           data.position_side == 1U - side &&
           expected->units == (side == 1 ? data.buy_exposure_units : data.sell_exposure_units);
}

/// \brief Copies relevant source facts into a historical versioned tuple.
Binding bind_source(const OperationKey &key, const dispatch::ManagedOpenCandidate &candidate,
                    const ManagedOpenCapabilitySnapshot &snapshot,
                    const WindowsSingleWriterLease &lease) {
    const auto &data = snapshot.data();
    Binding result;
    result.key = key;
    result.symbol = candidate.intent.symbol;
    result.side = static_cast<std::uint32_t>(candidate.intent.side);
    result.logical_volume = candidate.intent.logical_volume;
    result.quantity_domain = candidate.intent.quantity_domain;
    result.broker_volume = candidate.broker_volume;
    result.execution_mode = data.symbol.trade_exemode;
    result.quote = data.quote;
    result.deviation_points = candidate.intent.deviation_points;
    result.filling = static_cast<std::uint32_t>(candidate.intent.filling);
    result.account_margin_mode = static_cast<std::uint32_t>(data.account.margin_mode);
    result.account_trade_mode = static_cast<std::uint32_t>(data.account.trade_mode);
    result.symbol_trade_mode = data.symbol.trade_mode;
    result.order_modes = data.symbol.order_mode;
    result.filling_modes = data.symbol.filling_mode;
    result.minimum_units = data.minimum_units;
    result.maximum_units = data.maximum_units;
    result.directional_limit_units = data.directional_limit_units;
    result.source_directory = lease.directory().u8string();
    result.source_fencing_token = snapshot.fencing_token();
    result.source_runtime_generation = snapshot.runtime_generation();
    return result;
}

/// \brief Runs the reviewed pure validator only on sealed runtime data.
dispatch::ManagedOpenValidationResult validate_source(
    const dispatch::TypedManagedOpenIntent &intent,
    const ManagedOpenCapabilitySnapshot &snapshot, OperationKind kind) {
    const auto &data = snapshot.data();
    dispatch::SuppliedManagedOpenMetadata supplied;
    supplied.account = data.account;
    supplied.symbol_account = make_account_key(data.account);
    supplied.symbol = data.symbol;
    supplied.quote = data.quote;
    supplied.normalization = data.normalization;
    // book_matches proves an empty entry book or a non-increasing operation.
    supplied.directional_volume = 0.0;
    auto result = dispatch::validate_typed_managed_open(intent, supplied, kind);
    if (result.candidate && kind == OperationKind::close) {
        const auto reduce = result.candidate->broker_volume.units;
        if (reduce > data.position_units ||
            (reduce < data.position_units && data.position_units - reduce < data.minimum_units))
            return {dispatch::ManagedOpenValidationStatus::invalid_quantity, std::nullopt};
    }
    return result;
}

/// \brief An updated tick may confirm the original price but never silently reprice.
bool same_policy(const Binding &left, const Binding &right) {
    return left.key == right.key && left.symbol == right.symbol && left.side == right.side &&
           left.logical_volume == right.logical_volume && left.quantity_domain == right.quantity_domain &&
           left.broker_volume == right.broker_volume &&
           left.execution_mode == right.execution_mode && left.filling == right.filling &&
           left.deviation_points == right.deviation_points &&
           left.quote.has_value() == right.quote.has_value() &&
           (!left.quote || (right.quote->time_msc >= left.quote->time_msc &&
                            right.quote->bid == left.quote->bid && right.quote->ask == left.quote->ask)) &&
           left.account_margin_mode == right.account_margin_mode &&
           left.account_trade_mode == right.account_trade_mode &&
           left.symbol_trade_mode == right.symbol_trade_mode &&
           left.order_modes == right.order_modes && left.filling_modes == right.filling_modes &&
           left.minimum_units == right.minimum_units && left.maximum_units == right.maximum_units &&
           left.directional_limit_units == right.directional_limit_units &&
           left.source_directory == right.source_directory;
}

} // namespace

TypedManagedOpenRequestResult make_typed_managed_open_request(
    const OperationKey &key, const dispatch::TypedManagedOpenIntent &intent,
    const ManagedOpenCapabilitySnapshot &snapshot, const WindowsSingleWriterLease &lease) {
    return CanonicalManagedOpenRequest::create(key, intent, snapshot, lease, std::nullopt);
}

TypedManagedOpenRequestResult CanonicalManagedOpenRequest::create(
    const OperationKey &key, const dispatch::TypedManagedOpenIntent &intent,
    const ManagedOpenCapabilitySnapshot &snapshot, const WindowsSingleWriterLease &lease,
    std::optional<dispatch::ManagedPositionTarget> close,
    std::optional<dispatch::ManagedRemainderTarget> cancel) {
    TypedManagedOpenRequestResult result{Status::source_not_current, std::nullopt};
    if (!key.valid() || key.account != intent.account)
        return {Status::invalid_intent, std::nullopt};
    const bool held = lease.with_fencing_capability(key.account, snapshot.fencing_token(), [&] {
        if (!managed_open_capabilities_current(snapshot, lease))
            return;
        if (!book_matches(snapshot, close, cancel, static_cast<std::uint32_t>(intent.side),
                          intent.logical_volume)) {
            result.status = Status::exposure_blocked;
            return;
        }
        const auto kind = cancel ? OperationKind::cancel : close ? OperationKind::close : OperationKind::open;
        const auto validated = validate_source(intent, snapshot, kind);
        if (!validated.candidate) {
            result.status = Status::invalid_intent;
            return;
        }
        auto binding = bind_source(key, *validated.candidate, snapshot, lease);
        binding.close = close;
        binding.cancel = cancel;
        const auto json = dispatch::canonical_managed_open_json(binding);
        if (!json) {
            result.status = Status::invalid_binding;
            return;
        }
        binding.request_json = *json;
        auto payload = dispatch::encode_typed_managed_open_binding(binding);
        if (!payload) {
            result.status = Status::invalid_binding;
            return;
        }
        OperationRecord record;
        record.key = key;
        record.operation_kind = binding.operation_kind();
        record.revision = 1;
        record.request_payload = *payload;
        record.request_encoding = binding.encoding();
        if (!detail::typed_managed_open_decodes_in_runtime(record, snapshot.runtime_generation())) {
            result.status = Status::python_decode_failed;
            return;
        }
        if (!managed_open_capabilities_current(snapshot, lease))
            return;
        result.request = CanonicalManagedOpenRequest(std::move(binding), std::move(*payload), snapshot);
        result.status = Status::created;
    });
    return held ? result : TypedManagedOpenRequestResult{Status::source_not_current, std::nullopt};
}

JournalMutationResult persist_typed_managed_open_request(
    WindowsFileJournalStore &store, const CanonicalManagedOpenRequest &request,
    const WindowsSingleWriterLease &lease) {
    JournalMutationResult result{JournalMutationStatus::invalid_record, std::nullopt};
    if (!store.ready() || store.directory() != lease.directory() ||
        request.binding().source_directory != lease.directory().u8string())
        return result;
    const bool held = lease.with_fencing_capability(
        request.binding().key.account, request.source().fencing_token(), [&] {
            if (!managed_open_capabilities_current(request.source(), lease))
                return;
            // One handle to the existing journal, not another store/protocol. Only
            // queued creation is enabled; owner/descriptor/admission stay separate.
            OperationJournal journal(store);
            const auto &binding = request.binding();
            result = journal.create(binding.key, request.payload(), binding.operation_kind(),
                                    ManagedSettlementMode::legacy, binding.encoding());
        });
    return held ? result : JournalMutationResult{JournalMutationStatus::conflict, std::nullopt};
}

TypedManagedOpenRequestStatus revalidate_typed_managed_open_record(
    const OperationRecord &record, const ManagedOpenCapabilitySnapshot &snapshot,
    const WindowsSingleWriterLease &lease) {
    if (record.request_encoding == RequestPayloadEncoding::opaque ||
        !record.valid() || !dispatch::typed_managed_open_record_valid(record))
        return Status::invalid_binding;
    const auto binding = dispatch::decode_typed_managed_open_binding(record.request_payload);
    if (!binding)
        return Status::invalid_binding;
    // No source refresh can turn a may-have-sent historical record into new admission.
    if (journal_at_least_dispatching(record.journal_state))
        return Status::reconcile_only;
    if (record.operation_state != OperationState::queued &&
        record.operation_state != OperationState::prechecking)
        return Status::not_dispatchable;
    Status result = Status::source_not_current;
    const bool held = lease.with_fencing_capability(record.key.account, snapshot.fencing_token(), [&] {
        if (!managed_open_capabilities_current(snapshot, lease))
            return;
        if (!book_matches(snapshot, binding->close, binding->cancel, binding->side, binding->logical_volume)) {
            result = Status::exposure_blocked;
            return;
        }
        dispatch::TypedManagedOpenIntent intent{
            binding->key.account, binding->symbol,
            static_cast<dispatch::ManagedOpenSide>(binding->side), binding->logical_volume,
            static_cast<dispatch::ManagedOpenFilling>(binding->filling), binding->quantity_domain,
            static_cast<dispatch::ManagedExecution>(binding->execution_mode), binding->deviation_points};
        const auto validated = validate_source(intent, snapshot, binding->operation_kind());
        if (!validated.candidate ||
            !same_policy(*binding, bind_source(record.key, *validated.candidate, snapshot, lease))) {
            result = Status::capabilities_changed;
            return;
        }
        if (!detail::typed_managed_open_decodes_in_runtime(record, snapshot.runtime_generation())) {
            result = Status::python_decode_failed;
            return;
        }
        if (managed_open_capabilities_current(snapshot, lease))
            result = Status::pre_dispatch_match;
    });
    return held ? result : Status::source_not_current;
}

} // namespace mt5bridge::trade
