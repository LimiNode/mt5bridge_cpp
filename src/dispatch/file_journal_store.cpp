/// \file file_journal_store.cpp
/// \brief Implements the Windows-backed durable operation journal store.

#include <algorithm>
#include <array>
#include <limits>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <mt5bridge/dispatch/file_journal_store.hpp>
#include <mt5bridge/dispatch/file_broker_reversal_store.hpp>
#include <mt5bridge/dispatch/journal.hpp>

#include "file_store_support.hpp"
#include "typed_managed_open_binding.hpp"
#if defined(MT5BRIDGE_LEASE_TEST_HOOKS)
#include "file_journal_store_test_support.hpp"
#endif

namespace mt5bridge {
namespace {

using namespace file_store_support;

constexpr std::array<char, 8> kMagic{{'M', 'T', '5', 'J', 'N', 'L', '0', '1'}};
constexpr std::array<char, 8> kBrokerReversalMagic{{'M', 'T', '5', 'R', 'V', 'L', '0', '1'}};
constexpr std::uint32_t kLegacyFormatVersion = 1;
constexpr std::uint32_t kCausalFormatVersion = 2;
constexpr std::uint32_t kManagedVolumeFormatVersion = 3;
constexpr std::uint32_t kOperationKindFormatVersion = 4;
constexpr std::uint32_t kSettlementModeFormatVersion = 5;
constexpr std::uint32_t kResultSourceAnchorFormatVersion = 6;
/// \brief Adds an explicit request encoding; older payloads remain opaque.
constexpr std::uint32_t kRequestEncodingFormatVersion = 7;
/// \brief Typed records preserve terminal partial execution separately from volume.
constexpr std::uint32_t kTerminalRemainderVersion = 8;
/// \brief Exit consumption records carry the exact cumulative broker ticket set.
constexpr std::uint32_t kExitDealVersion = 9;
/// \brief Typed REMOVE has its own discriminator; no synthetic exit deals.
constexpr std::uint32_t kRemoveVersion = 10;
/// \brief Typed OPEN with a receipt-bound order and separate observation state.
constexpr std::uint32_t kOrderFirstVersion = 11;
/// \brief V11 plus a read-in-progress marker and bounded immutable OPEN deal witnesses.
constexpr std::uint32_t kOpeningWitnessVersion = 12;
/// \brief Same suffix on a terminal zero: never let a v12 reader treat it as clean.
constexpr std::uint32_t kDisputedZeroVersion = 13;
constexpr std::array<char, 8> kEpochMagic{{'M', 'T', '5', 'E', 'P', 'C', '0', '1'}};
constexpr std::uint32_t kEpochFormatVersion = 1;
constexpr std::uint32_t kMaxReconciliationPredicates = 1U << 20;
constexpr std::size_t kEnvelopeBytes = kMagic.size() + sizeof(std::uint32_t) +
                                        2U * sizeof(std::uint64_t);
constexpr std::size_t kMaxBodyBytes = 2U * (kMaxPayloadBytes + kMaxStringBytes) + 256U;
constexpr std::size_t kMaxRecordBytes = kEnvelopeBytes + kMaxBodyBytes;
constexpr std::uint32_t kBrokerReversalFormatVersion = 2;
constexpr std::size_t kBrokerReversalEnvelopeBytes = kBrokerReversalMagic.size() +
                                                      sizeof(std::uint32_t) +
                                                      2U * sizeof(std::uint64_t);
constexpr std::size_t kMaxBrokerReversalBodyBytes = 1024U;
constexpr std::size_t kMaxBrokerReversalRecordBytes =
    kBrokerReversalEnvelopeBytes + kMaxBrokerReversalBodyBytes;
constexpr std::size_t kEpochEnvelopeBytes = kEpochMagic.size() + sizeof(std::uint32_t) +
                                             2U * sizeof(std::uint64_t);
constexpr std::size_t kMaxEpochRecordBytes = kEpochEnvelopeBytes + kMaxStringBytes +
                                              sizeof(std::uint32_t) +
                                              2U * sizeof(std::uint64_t);

/// \brief Compares the durable reconciliation descriptor field-by-field.
bool same_reconciliation_descriptor(
    const std::optional<ReconciliationDescriptor> &left,
    const std::optional<ReconciliationDescriptor> &right) {
    if (left.has_value() != right.has_value())
        return false;
    if (!left)
        return true;
    if (left->account != right->account || left->trade_id != right->trade_id ||
        left->operation_id != right->operation_id ||
        left->requested_volume != right->requested_volume ||
        left->settled_state != right->settled_state ||
        left->baseline.account() != right->baseline.account() ||
        left->baseline.graph_instance_id() != right->baseline.graph_instance_id() ||
        left->baseline.graph_revision() != right->baseline.graph_revision() ||
        left->baseline.active_orders_revision() !=
            right->baseline.active_orders_revision() ||
        left->baseline.positions_revision() != right->baseline.positions_revision() ||
        left->baseline.history_orders_revision() !=
            right->baseline.history_orders_revision() ||
        left->baseline.history_deals_revision() !=
            right->baseline.history_deals_revision() ||
        left->predicates.size() != right->predicates.size())
        return false;
    for (std::size_t index = 0; index != left->predicates.size(); ++index) {
        const auto &left_predicate = left->predicates[index];
        const auto &right_predicate = right->predicates[index];
        if (left_predicate.kind != right_predicate.kind ||
            left_predicate.ticket != right_predicate.ticket ||
            left_predicate.baseline_present != right_predicate.baseline_present ||
            left_predicate.correlation_id != right_predicate.correlation_id ||
            left_predicate.expected_transition != right_predicate.expected_transition ||
            left_predicate.history_window.has_value() !=
                right_predicate.history_window.has_value() ||
            (left_predicate.history_window &&
             (left_predicate.history_window->from_msc !=
                  right_predicate.history_window->from_msc ||
              left_predicate.history_window->to_msc !=
                  right_predicate.history_window->to_msc)))
            return false;
    }
    return true;
}

/// \brief Compares fields that become immutable when a result is persisted.
bool same_result_source_tuple(const OperationRecord &left,
                              const OperationRecord &right) {
    return left.key == right.key &&
           left.operation_kind == right.operation_kind &&
           left.settlement_mode == right.settlement_mode &&
           left.request_encoding == right.request_encoding &&
           left.request_payload == right.request_payload &&
           left.result_payload == right.result_payload &&
           same_reconciliation_descriptor(left.reconciliation_descriptor,
                                          right.reconciliation_descriptor) &&
           left.reconciliation_bindings == right.reconciliation_bindings &&
           left.order_first.has_value() == right.order_first.has_value() &&
           left.result_source_revision == right.result_source_revision &&
           left.fencing_token == right.fencing_token;
}

/// \brief Keeps typed state/fencing monotonic even when a writer bypasses OperationJournal.
bool typed_state_cas_compatible(const OperationRecord &previous,
                                const OperationRecord &next) {
    if (previous.request_encoding == RequestPayloadEncoding::opaque)
        return true;
    if (next.order_first && previous.order_first &&
        !(*previous.order_first == *next.order_first)) {
        if (previous.order_first->terminal_empty()) {
            const auto &prior = *previous.order_first;
            const auto &proof = *next.order_first;
            if (prior.kind != proof.kind || prior.setup_msc != proof.setup_msc ||
                prior.time_msc != proof.time_msc || !prior.witnesses.empty())
                return false;
        } else if (previous.order_first->kind != OpeningObservationKind::waiting ||
            next.order_first->disputed_zero() ||
            !next.order_first->retains(*previous.order_first) ||
            previous.operation_state != OperationState::reconciling ||
            previous.journal_state != JournalState::reconciling ||
            next.settled_volume || (next.operation_state != OperationState::reconciling &&
                                    !next.order_first->terminal_empty()))
            return false;
    }
    if (!previous.order_first && next.order_first &&
        (previous.operation_state != OperationState::submitting ||
         next.operation_state != OperationState::submitting ||
         next.order_first->kind != OpeningObservationKind::waiting))
        return false;
    for (const auto &exit : previous.exit_deals) {
        const auto found = std::lower_bound(next.exit_deals.begin(), next.exit_deals.end(), exit.ticket,
            [](const ManagedExitDeal &deal, std::uint64_t ticket) { return deal.ticket < ticket; });
        if (found == next.exit_deals.end() || !(*found == exit))
            return false;
    }
    if (previous.remainder_final ||
        (previous.settled_volume && next.settled_volume < previous.settled_volume))
        return false;
    if (previous.journal_state != next.journal_state &&
        !OperationJournal::can_transition_journal(previous.journal_state, next.journal_state))
        return false;
    if (previous.operation_state != next.operation_state &&
        !OperationJournal::can_transition_operation(previous.operation_state, next.operation_state))
        return false;
    if (journal_at_least_dispatching(previous.journal_state) &&
        previous.fencing_token != next.fencing_token)
        return false;
    if (previous.operation_state == OperationState::prechecking &&
        (next.operation_state == OperationState::reconciling ||
         next.operation_state == OperationState::ambiguous) &&
        !journal_at_least_dispatching(previous.journal_state))
        return false;
    if (previous.operation_state != next.operation_state &&
        next.operation_state == OperationState::submitting &&
        next.journal_state != JournalState::dispatching)
        return false;
    if (next.operation_state == OperationState::accepted &&
        (!journal_at_least_result_persisted(next.journal_state) ||
         next.result_payload.empty()))
        return false;
    if (next.operation_state == OperationState::rejected &&
        previous.operation_state == OperationState::submitting &&
        (!journal_at_least_result_persisted(next.journal_state) ||
         next.result_payload.empty()))
        return false;
    if (next.journal_state == JournalState::result_persisted &&
        !next.order_first &&
        next.operation_state != OperationState::rejected &&
        next.reconciliation_descriptor &&
        descriptor_requires_result_bindings(*next.reconciliation_descriptor) &&
        !descriptor_bindings_complete(*next.reconciliation_descriptor,
                                      next.reconciliation_bindings))
        return false;
    return true;
}

/// \brief Preserves typed evidence contract with the existing pre-barrier baseline rebase.
bool typed_descriptor_cas_compatible(const OperationRecord &previous,
                                     const OperationRecord &next) {
    if (previous.request_encoding == RequestPayloadEncoding::opaque)
        return true;
    if (!previous.reconciliation_descriptor) {
        return !next.reconciliation_descriptor ||
            (previous.journal_state == JournalState::dispatch_intent_persisted &&
             next.journal_state == previous.journal_state &&
             previous.operation_state == OperationState::prechecking &&
             next.operation_state == previous.operation_state);
    }
    if (!next.reconciliation_descriptor)
        return false;
    if (same_reconciliation_descriptor(previous.reconciliation_descriptor,
                                       next.reconciliation_descriptor))
        return true;
    if (previous.journal_state != JournalState::dispatch_intent_persisted ||
        next.journal_state != previous.journal_state ||
        previous.operation_state != OperationState::prechecking ||
        next.operation_state != previous.operation_state)
        return false;
    auto rebased = previous.reconciliation_descriptor;
    rebased->baseline = next.reconciliation_descriptor->baseline;
    return same_reconciliation_descriptor(rebased, next.reconciliation_descriptor);
}

bool append_reconciliation_descriptor(
    std::vector<std::uint8_t> &bytes,
    const std::optional<ReconciliationDescriptor> &descriptor) {
    append_u32(bytes, descriptor ? 1u : 0u);
    if (!descriptor)
        return true;
    if (!descriptor->valid() ||
        descriptor->predicates.size() > (std::numeric_limits<std::uint32_t>::max)())
        return false;
    const auto &baseline = descriptor->baseline;
    if (!append_string(bytes, descriptor->account.server))
        return false;
    append_u64(bytes, descriptor->account.login);
    append_u64(bytes, descriptor->trade_id);
    append_u64(bytes, descriptor->operation_id);
    append_u64(bytes, descriptor->requested_volume);
    if (!append_string(bytes, baseline.account().server))
        return false;
    append_u64(bytes, baseline.account().login);
    append_u64(bytes, baseline.graph_instance_id());
    append_u64(bytes, baseline.graph_revision());
    append_u64(bytes, baseline.active_orders_revision());
    append_u64(bytes, baseline.positions_revision());
    append_u64(bytes, baseline.history_orders_revision());
    append_u64(bytes, baseline.history_deals_revision());
    append_u32(bytes, static_cast<std::uint32_t>(descriptor->settled_state));
    append_u32(bytes, static_cast<std::uint32_t>(descriptor->predicates.size()));
    for (const auto &predicate : descriptor->predicates) {
        append_u32(bytes, static_cast<std::uint32_t>(predicate.kind));
        append_u64(bytes, predicate.ticket);
        append_u32(bytes, predicate.history_window ? 1u : 0u);
        if (predicate.history_window) {
            append_u64(bytes, static_cast<std::uint64_t>(predicate.history_window->from_msc));
            append_u64(bytes, static_cast<std::uint64_t>(predicate.history_window->to_msc));
        }
        append_u32(bytes, predicate.baseline_present
                              ? (*predicate.baseline_present ? 2u : 1u)
                              : 0u);
        append_u64(bytes, predicate.correlation_id);
        append_u32(bytes, static_cast<std::uint32_t>(predicate.expected_transition));
    }
    return true;
}

bool append_reconciliation_bindings(
    std::vector<std::uint8_t> &bytes,
    const std::vector<ReconciliationBinding> &bindings) {
    if (bindings.size() > (std::numeric_limits<std::uint32_t>::max)())
        return false;
    append_u32(bytes, static_cast<std::uint32_t>(bindings.size()));
    for (const auto &binding : bindings) {
        if (!binding.valid())
            return false;
        append_u64(bytes, binding.correlation_id);
        append_u64(bytes, binding.broker_ticket);
    }
    return true;
}

bool read_reconciliation_descriptor(
    const std::vector<std::uint8_t> &bytes, std::size_t &offset,
    std::optional<ReconciliationDescriptor> &descriptor, bool extended,
    bool managed_extended) {
    if (offset == bytes.size())
        return true;
    std::uint32_t present = 0;
    if (!read_u32(bytes, offset, present) || present > 1)
        return false;
    if (present == 0)
        return true;

    AccountKey descriptor_account;
    std::string baseline_server;
    std::uint64_t baseline_login = 0;
    std::uint64_t trade_id = 0;
    std::uint64_t operation_id = 0;
    std::uint64_t requested_volume = 0;
    std::uint64_t graph_instance_id = 0;
    std::uint64_t graph_revision = 0;
    std::uint64_t active_orders_revision = 0;
    std::uint64_t positions_revision = 0;
    std::uint64_t history_orders_revision = 0;
    std::uint64_t history_deals_revision = 0;
    std::uint32_t settled_state = 0;
    std::uint32_t predicate_count = 0;
    if (!read_string(bytes, offset, descriptor_account.server) ||
        !read_u64(bytes, offset, descriptor_account.login) ||
        (extended && !read_u64(bytes, offset, trade_id)) ||
        (extended && !read_u64(bytes, offset, operation_id)) ||
        (managed_extended && !read_u64(bytes, offset, requested_volume)) ||
        !read_string(bytes, offset, baseline_server) ||
        !read_u64(bytes, offset, baseline_login) ||
        !read_u64(bytes, offset, graph_instance_id) ||
        !read_u64(bytes, offset, graph_revision) ||
        !read_u64(bytes, offset, active_orders_revision) ||
        !read_u64(bytes, offset, positions_revision) ||
        !read_u64(bytes, offset, history_orders_revision) ||
        !read_u64(bytes, offset, history_deals_revision) ||
        !read_u32(bytes, offset, settled_state) ||
        !read_u32(bytes, offset, predicate_count) ||
        predicate_count > kMaxReconciliationPredicates)
        return false;
    const AccountKey baseline_account{std::move(baseline_server), baseline_login};
    const auto baseline = ReconciliationBaseline::restore(
        baseline_account, graph_instance_id, graph_revision, active_orders_revision,
        positions_revision, history_orders_revision, history_deals_revision);
    if (!baseline)
        return false;
    ReconciliationDescriptor value{std::move(descriptor_account), *baseline, {},
                                   static_cast<OperationState>(settled_state), trade_id,
                                   operation_id, requested_volume};
    value.predicates.reserve(predicate_count);
    for (std::uint32_t index = 0; index < predicate_count; ++index) {
        std::uint32_t kind = 0;
        std::uint64_t ticket = 0;
        std::uint32_t has_window = 0;
        if (!read_u32(bytes, offset, kind) || !read_u64(bytes, offset, ticket) ||
            !read_u32(bytes, offset, has_window) || has_window > 1)
            return false;
        ReconciliationPredicate predicate;
        predicate.kind = static_cast<ReconciliationPredicateKind>(kind);
        predicate.ticket = ticket;
        if (has_window != 0) {
            std::uint64_t from = 0;
            std::uint64_t to = 0;
            if (!read_u64(bytes, offset, from) || !read_u64(bytes, offset, to))
                return false;
            predicate.history_window = ObservationWindow{
                static_cast<std::int64_t>(from), static_cast<std::int64_t>(to)};
        }
        if (extended) {
            std::uint32_t baseline_state = 0;
            std::uint32_t transition = 0;
            if (!read_u32(bytes, offset, baseline_state) || baseline_state > 2 ||
                !read_u64(bytes, offset, predicate.correlation_id) ||
                !read_u32(bytes, offset, transition))
                return false;
            if (baseline_state != 0)
                predicate.baseline_present = baseline_state == 2;
            predicate.expected_transition =
                static_cast<ReconciliationTransition>(transition);
        } else {
            // Version-one descriptors predate the causal metadata. Preserve
            // only their pre-dispatch compatibility: infer the conservative
            // default transition from the predicate kind, while leaving the
            // descriptor operation ids unset so a post-dispatch record still
            // fails closed during OperationRecord::valid().
            const bool absence =
                predicate.kind == ReconciliationPredicateKind::active_order_absent ||
                predicate.kind == ReconciliationPredicateKind::position_absent ||
                predicate.kind == ReconciliationPredicateKind::history_order_absent ||
                predicate.kind == ReconciliationPredicateKind::history_deal_absent;
            predicate = with_reconciliation_transition(std::move(predicate), absence);
        }
        value.predicates.push_back(std::move(predicate));
    }
    if (!value.valid())
        return false;
    descriptor = std::move(value);
    return true;
}

std::optional<std::vector<std::uint8_t>> serialize_body(const OperationRecord &record) {
    std::vector<std::uint8_t> body;
    body.reserve(128 + record.key.account.server.size() + record.request_payload.size() +
                 record.result_payload.size());
    if (!append_string(body, record.key.account.server) ||
        !append_payload(body, record.request_payload) ||
        !append_payload(body, record.result_payload))
        return std::nullopt;
    append_u64(body, record.key.account.login);
    append_u64(body, record.key.trade_id);
    append_u64(body, record.key.operation_id);
    append_u32(body, static_cast<std::uint32_t>(record.operation_state));
    append_u32(body, static_cast<std::uint32_t>(record.journal_state));
    append_u64(body, record.revision);
    append_u64(body, record.result_source_revision);
    append_u64(body, record.fencing_token);
    append_u64(body, record.settled_volume);
    append_u32(body, static_cast<std::uint32_t>(record.operation_kind));
    append_u32(body, static_cast<std::uint32_t>(record.settlement_mode));
    append_u32(body, static_cast<std::uint32_t>(record.request_encoding));
    if (!append_reconciliation_descriptor(body, record.reconciliation_descriptor))
        return std::nullopt;
    if (!append_reconciliation_bindings(body, record.reconciliation_bindings))
        return std::nullopt;
    if (record.request_encoding != RequestPayloadEncoding::opaque)
        append_u32(body, record.remainder_final ? 1U : 0U);
    if (record.request_encoding == RequestPayloadEncoding::typed_managed_close) {
        append_u32(body, static_cast<std::uint32_t>(record.exit_deals.size()));
        for (const auto &deal : record.exit_deals) {
            append_u64(body, deal.ticket);
            append_u64(body, deal.nanolots);
            append_u64(body, static_cast<std::uint64_t>(deal.time_msc));
        }
    }
    if (record.order_first) {
        const auto &proof = *record.order_first;
        append_u32(body, static_cast<std::uint32_t>(proof.kind));
        append_u64(body, proof.deal);
        append_u64(body, proof.position);
        append_u64(body, proof.nanolots);
        append_u64(body, static_cast<std::uint64_t>(proof.setup_msc));
        append_u64(body, static_cast<std::uint64_t>(proof.time_msc));
        if (proof.observing || !proof.witnesses.empty()) {
            append_u32(body, proof.observing ? 1U : 0U);
            append_u32(body, static_cast<std::uint32_t>(proof.witnesses.size()));
            for (const auto &seen : proof.witnesses) {
                append_u64(body, seen.ticket);
                append_u64(body, seen.position);
                append_u64(body, seen.nanolots);
                append_u64(body, static_cast<std::uint64_t>(seen.time_msc));
            }
        }
    }
    return body;
}

std::optional<std::vector<std::uint8_t>> serialize_record(const OperationRecord &record) {
    const auto body = serialize_body(record);
    if (!body || body->size() > kMaxBodyBytes)
        return std::nullopt;

    std::vector<std::uint8_t> result;
    result.reserve(kMagic.size() + sizeof(std::uint32_t) + 2 * sizeof(std::uint64_t) +
                   body->size());
    result.insert(result.end(), kMagic.begin(), kMagic.end());
    const bool witnessed = record.order_first &&
        (record.order_first->observing || !record.order_first->witnesses.empty());
    append_u32(result, record.order_first && record.order_first->disputed_zero() ? kDisputedZeroVersion :
                      witnessed ? kOpeningWitnessVersion :
                      record.order_first ? kOrderFirstVersion :
                      record.request_encoding == RequestPayloadEncoding::opaque
                          ? kRequestEncodingFormatVersion :
                      record.request_encoding == RequestPayloadEncoding::typed_managed_open
                          ? kTerminalRemainderVersion :
                      record.request_encoding == RequestPayloadEncoding::typed_managed_close
                          ? kExitDealVersion : kRemoveVersion);
    append_u64(result, static_cast<std::uint64_t>(body->size()));
    append_u64(result, checksum(*body));
    result.insert(result.end(), body->begin(), body->end());
    return result;
}

std::optional<OperationRecord> deserialize_record(const std::vector<std::uint8_t> &bytes) {
    if (bytes.size() < kEnvelopeBytes || bytes.size() > kMaxRecordBytes ||
        !std::equal(kMagic.begin(), kMagic.end(), bytes.begin()))
        return std::nullopt;

    std::size_t offset = kMagic.size();
    std::uint32_t version = 0;
    std::uint64_t body_size = 0;
    std::uint64_t expected_checksum = 0;
    if (!read_u32(bytes, offset, version) || !read_u64(bytes, offset, body_size) ||
        !read_u64(bytes, offset, expected_checksum) ||
        (version != kDisputedZeroVersion && version != kOpeningWitnessVersion && version != kOrderFirstVersion &&
         version != kRemoveVersion && version != kExitDealVersion &&
         version != kTerminalRemainderVersion &&
         version != kRequestEncodingFormatVersion &&
         version != kResultSourceAnchorFormatVersion &&
         version != kSettlementModeFormatVersion &&
         version != kOperationKindFormatVersion &&
         version != kManagedVolumeFormatVersion &&
         version != kCausalFormatVersion && version != kLegacyFormatVersion) ||
        body_size > kMaxBodyBytes || body_size != bytes.size() - offset)
        return std::nullopt;

    const std::vector<std::uint8_t> body(
        bytes.begin() + static_cast<std::ptrdiff_t>(offset), bytes.end());
    if (checksum(body) != expected_checksum)
        return std::nullopt;

    OperationRecord record;
    std::size_t body_offset = 0;
    if (!read_string(body, body_offset, record.key.account.server) ||
        !read_payload(body, body_offset, record.request_payload) ||
        !read_payload(body, body_offset, record.result_payload) ||
        !read_u64(body, body_offset, record.key.account.login) ||
        !read_u64(body, body_offset, record.key.trade_id) ||
        !read_u64(body, body_offset, record.key.operation_id))
        return std::nullopt;

    std::uint32_t operation_state = 0;
    std::uint32_t journal_state = 0;
    std::uint32_t operation_kind = 0;
    std::uint32_t settlement_mode = 0;
    std::uint32_t request_encoding = 0;
    if (!read_u32(body, body_offset, operation_state) ||
        !read_u32(body, body_offset, journal_state) ||
        !read_u64(body, body_offset, record.revision) ||
        (version >= kResultSourceAnchorFormatVersion &&
         !read_u64(body, body_offset, record.result_source_revision)) ||
        !read_u64(body, body_offset, record.fencing_token) ||
        (version >= kManagedVolumeFormatVersion &&
         !read_u64(body, body_offset, record.settled_volume)) ||
        (version >= kOperationKindFormatVersion &&
         !read_u32(body, body_offset, operation_kind)) ||
        (version >= kSettlementModeFormatVersion &&
         !read_u32(body, body_offset, settlement_mode)) ||
        (version >= kRequestEncodingFormatVersion &&
         !read_u32(body, body_offset, request_encoding)) ||
        !read_reconciliation_descriptor(body, body_offset,
                                        record.reconciliation_descriptor,
                                        version >= kCausalFormatVersion,
                                        version >= kManagedVolumeFormatVersion))
        return std::nullopt;
    if (version >= kCausalFormatVersion) {
        std::uint32_t binding_count = 0;
        if (!read_u32(body, body_offset, binding_count) ||
            binding_count > kMaxReconciliationPredicates)
            return std::nullopt;
        record.reconciliation_bindings.reserve(binding_count);
        for (std::uint32_t index = 0; index < binding_count; ++index) {
            ReconciliationBinding binding;
            if (!read_u64(body, body_offset, binding.correlation_id) ||
                !read_u64(body, body_offset, binding.broker_ticket) ||
                !binding.valid())
                return std::nullopt;
            record.reconciliation_bindings.push_back(binding);
        }
    }
    if (version >= kTerminalRemainderVersion) {
        std::uint32_t final = 0;
        if (!read_u32(body, body_offset, final) || final > 1 || request_encoding == 0)
            return std::nullopt;
        record.remainder_final = final == 1;
    }
    const bool close = request_encoding ==
        static_cast<std::uint32_t>(RequestPayloadEncoding::typed_managed_close);
    const bool cancel = request_encoding ==
        static_cast<std::uint32_t>(RequestPayloadEncoding::typed_managed_cancel);
    if (close != (version == kExitDealVersion) || cancel != (version == kRemoveVersion))
        return std::nullopt;
    if (close) {
        std::uint32_t count = 0;
        if (!read_u32(body, body_offset, count) || count > kMaxManagedExitDeals)
            return std::nullopt;
        for (std::uint32_t i = 0; i < count; ++i) {
            ManagedExitDeal deal;
            std::uint64_t time = 0;
            if (!read_u64(body, body_offset, deal.ticket) ||
                !read_u64(body, body_offset, deal.nanolots) ||
                !read_u64(body, body_offset, time) ||
                time > static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)()))
                return std::nullopt;
            deal.time_msc = static_cast<std::int64_t>(time);
            record.exit_deals.push_back(deal);
        }
    }
    if (version >= kOrderFirstVersion) {
        auto &proof = record.order_first.emplace();
        std::uint32_t kind = 0;
        std::uint64_t setup = 0;
        std::uint64_t time = 0;
        if (!read_u32(body, body_offset, kind) ||
            !read_u64(body, body_offset, proof.deal) ||
            !read_u64(body, body_offset, proof.position) ||
            !read_u64(body, body_offset, proof.nanolots) ||
            !read_u64(body, body_offset, setup) || setup > INT64_MAX ||
            !read_u64(body, body_offset, time) || time > INT64_MAX)
            return std::nullopt;
        proof.kind = static_cast<OpeningObservationKind>(kind);
        proof.setup_msc = static_cast<std::int64_t>(setup);
        proof.time_msc = static_cast<std::int64_t>(time);
        if (version >= kOpeningWitnessVersion) {
            if (proof.terminal_empty() != (version == kDisputedZeroVersion))
                return std::nullopt;
            std::uint32_t reading = 0, count = 0;
            if (!read_u32(body, body_offset, reading) || reading > 1 ||
                !read_u32(body, body_offset, count) || (!reading && !count) || count > kMaxOpeningWitnesses ||
                body.size() - body_offset != count * 4U * sizeof(std::uint64_t))
                return std::nullopt;
            proof.observing = reading != 0;
            proof.witnesses.resize(count);
            for (auto &seen : proof.witnesses) {
                if (!read_u64(body, body_offset, seen.ticket) ||
                    !read_u64(body, body_offset, seen.position) ||
                    !read_u64(body, body_offset, seen.nanolots) ||
                    !read_u64(body, body_offset, time) || time > INT64_MAX)
                    return std::nullopt;
                seen.time_msc = static_cast<std::int64_t>(time);
            }
        }
    }
    if (body_offset != body.size())
        return std::nullopt;
    record.operation_state = static_cast<OperationState>(operation_state);
    record.journal_state = static_cast<JournalState>(journal_state);
    record.request_encoding = static_cast<RequestPayloadEncoding>(request_encoding);
    if (version == kRequestEncodingFormatVersion &&
        record.request_encoding == RequestPayloadEncoding::typed_managed_open) {
        // V7 predates nanolots and cannot represent a terminal partial.
        const auto binding = dispatch::decode_typed_managed_open_binding(record.request_payload);
        if (!binding || binding->quantity_domain != dispatch::ManagedQuantityDomain::whole_lots)
            return std::nullopt;
    }
    if (version >= kOperationKindFormatVersion)
        record.operation_kind = static_cast<OperationKind>(operation_kind);
    if (version >= kSettlementModeFormatVersion)
        record.settlement_mode = static_cast<ManagedSettlementMode>(settlement_mode);
    if (version == kManagedVolumeFormatVersion &&
        record.reconciliation_descriptor &&
        record.reconciliation_descriptor->requested_volume != 0)
        record.operation_kind = OperationKind::open;
    return record.valid() && dispatch::typed_managed_open_record_valid(record)
        ? std::optional<OperationRecord>(std::move(record)) : std::nullopt;
}

void append_broker_volume(std::vector<std::uint8_t> &bytes,
                          const BrokerVolume &volume) {
    append_u64(bytes, volume.units);
    append_u32(bytes, volume.scale);
    append_u64(bytes, volume.step_units);
}

bool read_broker_volume(const std::vector<std::uint8_t> &bytes, std::size_t &offset,
                        BrokerVolume &volume) {
    return read_u64(bytes, offset, volume.units) &&
           read_u32(bytes, offset, volume.scale) &&
           read_u64(bytes, offset, volume.step_units);
}

std::optional<std::vector<std::uint8_t>> serialize_broker_reversal_body(
    const BrokerReversalRecord &record) {
    if (!record.valid())
        return std::nullopt;
    std::vector<std::uint8_t> body;
    body.reserve(256 + record.account.server.size() + record.symbol.size());
    if (!append_string(body, record.account.server) || !append_string(body, record.symbol))
        return std::nullopt;
    append_u64(body, record.account.login);
    append_u32(body, static_cast<std::uint32_t>(record.margin_mode));
    append_u64(body, record.deal_ticket);
    append_u64(body, record.order_ticket);
    append_u64(body, record.deal_position_id);
    append_u32(body, static_cast<std::uint32_t>(record.deal_entry));
    append_u64(body, record.pre_position_identifier);
    append_u32(body, static_cast<std::uint32_t>(record.pre_direction));
    append_broker_volume(body, record.pre_volume);
    append_u64(body, record.post_position_identifier);
    append_u32(body, static_cast<std::uint32_t>(record.post_direction));
    append_broker_volume(body, record.post_volume);
    append_u32(body, static_cast<std::uint32_t>(record.deal_direction));
    append_broker_volume(body, record.deal_volume);
    append_broker_volume(body, record.broker_close_leg);
    append_broker_volume(body, record.broker_reverse_open_leg);
    append_u64(body, record.provenance.graph_instance_id);
    append_u64(body, record.provenance.pre_graph_revision);
    append_u64(body, record.provenance.post_graph_revision);
    append_u64(body, record.provenance.pre_positions_revision);
    append_u64(body, record.provenance.post_positions_revision);
    append_u64(body, record.provenance.history_deals_revision);
    append_u64(body, record.provenance.evidence_digest);
    return body.size() <= kMaxBrokerReversalBodyBytes
               ? std::optional<std::vector<std::uint8_t>>(std::move(body))
               : std::nullopt;
}

std::optional<std::vector<std::uint8_t>> serialize_broker_reversal(
    const BrokerReversalRecord &record) {
    const auto body = serialize_broker_reversal_body(record);
    if (!body)
        return std::nullopt;
    std::vector<std::uint8_t> result;
    result.reserve(kBrokerReversalEnvelopeBytes + body->size());
    result.insert(result.end(), kBrokerReversalMagic.begin(), kBrokerReversalMagic.end());
    append_u32(result, kBrokerReversalFormatVersion);
    append_u64(result, static_cast<std::uint64_t>(body->size()));
    append_u64(result, checksum(*body));
    result.insert(result.end(), body->begin(), body->end());
    return result;
}

std::optional<BrokerReversalRecord> deserialize_broker_reversal(
    const std::vector<std::uint8_t> &bytes) {
    if (bytes.size() < kBrokerReversalEnvelopeBytes ||
        bytes.size() > kMaxBrokerReversalRecordBytes ||
        !std::equal(kBrokerReversalMagic.begin(), kBrokerReversalMagic.end(), bytes.begin()))
        return std::nullopt;

    std::size_t offset = kBrokerReversalMagic.size();
    std::uint32_t version = 0;
    std::uint64_t body_size = 0;
    std::uint64_t expected_checksum = 0;
    if (!read_u32(bytes, offset, version) || !read_u64(bytes, offset, body_size) ||
        !read_u64(bytes, offset, expected_checksum) ||
        version != kBrokerReversalFormatVersion ||
        body_size > kMaxBrokerReversalBodyBytes || body_size != bytes.size() - offset)
        return std::nullopt;

    const std::vector<std::uint8_t> body(
        bytes.begin() + static_cast<std::ptrdiff_t>(offset), bytes.end());
    if (checksum(body) != expected_checksum)
        return std::nullopt;

    BrokerReversalRecord record;
    std::size_t body_offset = 0;
    std::uint32_t margin_mode = 0;
    std::uint32_t deal_entry = 0;
    std::uint32_t pre_direction = 0;
    std::uint32_t post_direction = 0;
    std::uint32_t deal_direction = 0;
    if (!read_string(body, body_offset, record.account.server) ||
        !read_string(body, body_offset, record.symbol) ||
        !read_u64(body, body_offset, record.account.login) ||
        !read_u32(body, body_offset, margin_mode) ||
        !read_u64(body, body_offset, record.deal_ticket) ||
        !read_u64(body, body_offset, record.order_ticket) ||
        !read_u64(body, body_offset, record.deal_position_id) ||
        !read_u32(body, body_offset, deal_entry) ||
        !read_u64(body, body_offset, record.pre_position_identifier) ||
        !read_u32(body, body_offset, pre_direction) ||
        !read_broker_volume(body, body_offset, record.pre_volume) ||
        !read_u64(body, body_offset, record.post_position_identifier) ||
        !read_u32(body, body_offset, post_direction) ||
        !read_broker_volume(body, body_offset, record.post_volume) ||
        !read_u32(body, body_offset, deal_direction) ||
        !read_broker_volume(body, body_offset, record.deal_volume) ||
        !read_broker_volume(body, body_offset, record.broker_close_leg) ||
        !read_broker_volume(body, body_offset, record.broker_reverse_open_leg) ||
        !read_u64(body, body_offset, record.provenance.graph_instance_id) ||
        !read_u64(body, body_offset, record.provenance.pre_graph_revision) ||
        !read_u64(body, body_offset, record.provenance.post_graph_revision) ||
        !read_u64(body, body_offset, record.provenance.pre_positions_revision) ||
        !read_u64(body, body_offset, record.provenance.post_positions_revision) ||
        !read_u64(body, body_offset, record.provenance.history_deals_revision) ||
        !read_u64(body, body_offset, record.provenance.evidence_digest) ||
        body_offset != body.size())
        return std::nullopt;
    record.margin_mode = static_cast<BrokerMarginMode>(margin_mode);
    record.deal_entry = static_cast<BrokerDealEntry>(deal_entry);
    record.pre_direction = static_cast<BrokerPositionDirection>(pre_direction);
    record.post_direction = static_cast<BrokerPositionDirection>(post_direction);
    record.deal_direction = static_cast<BrokerPositionDirection>(deal_direction);
    return record.valid() ? std::optional<BrokerReversalRecord>(std::move(record))
                          : std::nullopt;
}

#if defined(_WIN32)

ReadStatus read_file(const std::filesystem::path &path,
                     std::optional<OperationRecord> &record,
                     std::string &error) {
    std::vector<std::uint8_t> bytes;
    const auto status = read_bytes_file(path, kMaxRecordBytes, bytes, error);
    if (status != ReadStatus::valid)
        return status;
    record = deserialize_record(bytes);
    return record ? ReadStatus::valid : ReadStatus::malformed;
}

ReadStatus read_broker_reversal_file(
    const std::filesystem::path &path,
    std::optional<BrokerReversalRecord> &record,
    std::string &error) {
    std::vector<std::uint8_t> bytes;
    const auto status = read_bytes_file(path, kMaxBrokerReversalRecordBytes, bytes, error);
    if (status != ReadStatus::valid)
        return status;
    record = deserialize_broker_reversal(bytes);
    return record ? ReadStatus::valid : ReadStatus::malformed;
}

std::string hex_bytes(const std::string &value) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string result;
    result.reserve(value.size() * 2);
    for (const unsigned char byte : value) {
        result.push_back(digits[byte >> 4]);
        result.push_back(digits[byte & 0x0f]);
    }
    return result;
}

std::filesystem::path lease_path(const std::filesystem::path &directory,
                                 const AccountKey &account, const char *suffix) {
    const std::string filename = "lease-" + hex_bytes(account.server) + "-" +
                                 hex_u64(account.login);
    return directory / widen_ascii(filename + suffix);
}

std::optional<std::vector<std::uint8_t>> serialize_epoch(const AccountKey &account,
                                                         std::uint64_t epoch) {
    if (!account.valid() || epoch == 0)
        return std::nullopt;
    std::vector<std::uint8_t> body;
    if (!append_string(body, account.server))
        return std::nullopt;
    append_u64(body, account.login);
    append_u64(body, epoch);

    std::vector<std::uint8_t> result;
    result.insert(result.end(), kEpochMagic.begin(), kEpochMagic.end());
    append_u32(result, kEpochFormatVersion);
    append_u64(result, static_cast<std::uint64_t>(body.size()));
    append_u64(result, checksum(body));
    result.insert(result.end(), body.begin(), body.end());
    return result.size() <= kMaxEpochRecordBytes
               ? std::optional<std::vector<std::uint8_t>>(std::move(result))
               : std::nullopt;
}

bool deserialize_epoch(const std::vector<std::uint8_t> &bytes,
                       const AccountKey &expected_account, std::uint64_t &epoch,
                       std::string &error) {
    if (bytes.size() < kEpochEnvelopeBytes || bytes.size() > kMaxEpochRecordBytes ||
        !std::equal(kEpochMagic.begin(), kEpochMagic.end(), bytes.begin())) {
        error = "fencing epoch envelope is malformed";
        return false;
    }
    std::size_t offset = kEpochMagic.size();
    std::uint32_t version = 0;
    std::uint64_t body_size = 0;
    std::uint64_t expected_checksum = 0;
    if (!read_u32(bytes, offset, version) || !read_u64(bytes, offset, body_size) ||
        !read_u64(bytes, offset, expected_checksum) || version != kEpochFormatVersion ||
        body_size != bytes.size() - offset) {
        error = "fencing epoch envelope is malformed";
        return false;
    }
    const std::vector<std::uint8_t> body(
        bytes.begin() + static_cast<std::ptrdiff_t>(offset), bytes.end());
    if (checksum(body) != expected_checksum) {
        error = "fencing epoch checksum mismatch";
        return false;
    }
    std::size_t body_offset = 0;
    AccountKey account;
    if (!read_string(body, body_offset, account.server) ||
        !read_u64(body, body_offset, account.login) ||
        !read_u64(body, body_offset, epoch) || body_offset != body.size() ||
        account != expected_account || epoch == 0) {
        error = "fencing epoch identity or value is malformed";
        return false;
    }
    return true;
}

bool read_epoch(const std::filesystem::path &path, const AccountKey &account,
                std::uint64_t &epoch, std::string &error) {
    const HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) {
            epoch = 0;
            return true;
        }
        error = win32_error("CreateFileW(epoch)", code);
        return false;
    }

    LARGE_INTEGER size{};
    if (!GetFileSizeEx(handle, &size) || size.QuadPart < 0 ||
        static_cast<unsigned long long>(size.QuadPart) > kMaxEpochRecordBytes) {
        error = size.QuadPart < 0 ? "fencing epoch has an invalid size"
                                  : "fencing epoch is malformed";
        CloseHandle(handle);
        return false;
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size.QuadPart));
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const DWORD requested = static_cast<DWORD>(
            std::min<std::size_t>(bytes.size() - offset, (std::numeric_limits<DWORD>::max)()));
        DWORD read = 0;
        if (!ReadFile(handle, bytes.data() + offset, requested, &read, nullptr) || read == 0) {
            error = win32_error("ReadFile(epoch)");
            CloseHandle(handle);
            return false;
        }
        offset += read;
    }
    CloseHandle(handle);
    return deserialize_epoch(bytes, account, epoch, error);
}

bool write_epoch(const std::filesystem::path &path, const AccountKey &account,
                 std::uint64_t epoch, std::string &error) {
    const auto bytes = serialize_epoch(account, epoch);
    if (!bytes) {
        error = "fencing epoch cannot be serialized";
        return false;
    }
    const std::filesystem::path temporary(path.wstring() + L".tmp");
    DeleteFileW(temporary.c_str());
    if (!write_file(temporary, *bytes, error))
        return false;
    if (!MoveFileExW(temporary.c_str(), path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        error = win32_error("MoveFileExW(epoch)");
        DeleteFileW(temporary.c_str());
        return false;
    }
    return true;
}

#endif

std::filesystem::path record_path(const std::filesystem::path &directory,
                                  const OperationKey &key) {
    const std::string suffix = "op-" + hex_u64(fnv1a(key.account.server)) + "-" +
                               hex_u64(key.account.login) + "-" + hex_u64(key.trade_id) + "-" +
                               hex_u64(key.operation_id) + ".bin";
#if defined(_WIN32)
    return directory / widen_ascii(suffix);
#else
    return directory / suffix;
#endif
}

std::filesystem::path broker_reversal_path(const std::filesystem::path &directory,
                                           const BrokerReversalKey &key) {
    const std::string suffix = "rev-" + hex_u64(fnv1a(key.account.server)) + "-" +
                               hex_u64(key.account.login) + "-" +
                               hex_u64(key.deal_ticket) + ".bin";
#if defined(_WIN32)
    return directory / widen_ascii(suffix);
#else
    return directory / suffix;
#endif
}

void set_error(std::string &target, std::string value) { target = std::move(value); }

} // namespace

#if defined(_WIN32)
struct WindowsSingleWriterLease::State {
    HANDLE lock = INVALID_HANDLE_VALUE;
#if defined(MT5BRIDGE_LEASE_TEST_HOOKS)
    std::function<void()> contention_hook;
#endif

    ~State() {
        if (lock != INVALID_HANDLE_VALUE)
            CloseHandle(lock);
    }
};
#else
struct WindowsSingleWriterLease::State {};
#endif

#if defined(MT5BRIDGE_LEASE_TEST_HOOKS)
void WindowsSingleWriterLeaseTestAccess::set_contention_hook(
    WindowsSingleWriterLease &lease, std::function<void()> hook) {
#if defined(_WIN32)
    if (lease.state_)
        lease.state_->contention_hook = std::move(hook);
#else
    (void)lease;
    (void)hook;
#endif
}
#endif

WindowsFileJournalStore::WindowsFileJournalStore(std::filesystem::path directory)
    : directory_(std::move(directory)) {
#if defined(_WIN32)
    try {
        if (directory_.empty()) {
            set_error(last_error_, "journal directory is empty");
            return;
        }
        const auto absolute_directory = std::filesystem::absolute(directory_);
        std::filesystem::create_directories(absolute_directory);
        if (!std::filesystem::is_directory(absolute_directory)) {
            set_error(last_error_, "journal path is not a directory");
            return;
        }
        directory_ = std::filesystem::weakly_canonical(absolute_directory);
        ready_ = true;
    } catch (const std::filesystem::filesystem_error &error) {
        set_error(last_error_, error.what());
    }
#else
    (void)directory_;
    set_error(last_error_, "WindowsFileJournalStore requires Windows");
#endif
}

WindowsSingleWriterLease::WindowsSingleWriterLease(std::filesystem::path directory,
                                                   AccountKey account)
    : directory_(std::move(directory)), account_(std::move(account)) {
#if defined(_WIN32)
    try {
        const auto fail = [this](std::string message) {
            set_error(last_error_, std::move(message));
            ready_ = false;
            token_ = 0;
            state_.reset();
        };
        if (!account_.valid()) {
            set_error(last_error_, "invalid lease account");
            return;
        }
        if (directory_.empty()) {
            set_error(last_error_, "lease directory is empty");
            return;
        }
        const auto absolute_directory = std::filesystem::absolute(directory_);
        std::filesystem::create_directories(absolute_directory);
        if (!std::filesystem::is_directory(absolute_directory)) {
            set_error(last_error_, "lease path is not a directory");
            return;
        }
        directory_ = std::filesystem::weakly_canonical(absolute_directory);
        state_ = std::make_unique<State>();
        const auto lock = lease_path(directory_, account_, ".lock");
        state_->lock = CreateFileW(lock.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                   OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (state_->lock == INVALID_HANDLE_VALUE) {
            fail(win32_error("CreateFileW(lease lock)"));
            return;
        }

        const auto epoch = lease_path(directory_, account_, ".epoch");
        std::uint64_t previous = 0;
        if (!read_epoch(epoch, account_, previous, last_error_)) {
            const auto error = last_error_;
            fail(error);
            return;
        }
        if (previous == (std::numeric_limits<std::uint64_t>::max)()) {
            fail("fencing epoch exhausted");
            return;
        }
        token_ = previous + 1;
        if (!write_epoch(epoch, account_, token_, last_error_)) {
            const auto error = last_error_;
            fail(error);
            return;
        }
        ready_ = true;
    } catch (const std::filesystem::filesystem_error &error) {
        set_error(last_error_, error.what());
        state_.reset();
        token_ = 0;
    } catch (const std::exception &error) {
        set_error(last_error_, error.what());
        state_.reset();
        token_ = 0;
    }
#else
    (void)directory_;
    (void)account_;
    set_error(last_error_, "WindowsSingleWriterLease requires Windows");
#endif
}

WindowsSingleWriterLease::~WindowsSingleWriterLease() = default;

std::optional<std::uint64_t> WindowsSingleWriterLease::held_fencing_token(
    const AccountKey &account) const {
    if (!ready_ || token_ == 0 || account != account_)
        return std::nullopt;
    return token_;
}

bool WindowsSingleWriterLease::with_fencing_capability(
    const AccountKey &account, std::uint64_t token,
    const std::function<void()> &publication) const {
    std::unique_lock<std::recursive_mutex> guard(capability_mutex_, std::defer_lock);
    if (!guard.try_lock()) {
#if defined(MT5BRIDGE_LEASE_TEST_HOOKS) && defined(_WIN32)
        if (state_ && state_->contention_hook)
            state_->contention_hook();
#endif
        guard.lock();
    }
    if (!ready_ || token_ == 0 || token != token_ || account != account_ || !publication)
        return false;
    publication();
    return true;
}

StoreCommitStatus WindowsFileJournalStore::commit(
    const OperationRecord &record, std::optional<std::uint64_t> expected_revision) {
    return commit_record(record, expected_revision, false);
}

StoreCommitStatus WindowsFileJournalStore::commit_record(
    const OperationRecord &record, std::optional<std::uint64_t> expected_revision,
    bool publishing_observation) {
#if defined(_WIN32)
    last_error_.clear();
    if (!ready_ || !record.valid() || !dispatch::typed_managed_open_record_valid(record)) {
        set_error(last_error_, ready_ ? "invalid operation record" : "journal store is unavailable");
        return StoreCommitStatus::io_error;
    }
    if ((!expected_revision && record.revision != 1) ||
        (expected_revision &&
         (*expected_revision == (std::numeric_limits<std::uint64_t>::max)() ||
          record.revision != *expected_revision + 1))) {
        set_error(last_error_, "record revision does not follow compare-and-commit expectation");
        return StoreCommitStatus::io_error;
    }
    if (!expected_revision && record.request_encoding != RequestPayloadEncoding::opaque &&
        (record.journal_state != JournalState::created ||
         record.operation_state != OperationState::queued ||
         record.result_source_revision != 0 || record.fencing_token != 0 ||
         record.settled_volume != 0 || !record.result_payload.empty() ||
         !record.reconciliation_bindings.empty() || record.reconciliation_descriptor)) {
        set_error(last_error_, "typed OPEN must be created as an empty queued record");
        return StoreCommitStatus::conflict;
    }

    const auto bytes = serialize_record(record);
    if (!bytes) {
        set_error(last_error_, "operation record exceeds the storage limits");
        return StoreCommitStatus::io_error;
    }

    FileLock lock(directory_ / L".journal.lock");
    if (!lock.acquired()) {
        last_error_ = lock.error();
        return StoreCommitStatus::io_error;
    }

    const auto target = record_path(directory_, record.key);
    std::optional<OperationRecord> existing;
    std::string read_error;
    const ReadStatus status = read_file(target, existing, read_error);
    if (status == ReadStatus::malformed || status == ReadStatus::io_error) {
        set_error(last_error_, status == ReadStatus::malformed ? "malformed journal record"
                                                                 : read_error);
        return StoreCommitStatus::io_error;
    }
    if (!expected_revision) {
        if (status == ReadStatus::valid)
            return StoreCommitStatus::conflict;
    } else if (status != ReadStatus::valid || !existing || existing->key != record.key ||
               existing->revision != *expected_revision) {
        return StoreCommitStatus::conflict;
    }
    if (status == ReadStatus::valid && existing) {
        const bool observation_changed = existing->order_first && record.order_first &&
            !(*existing->order_first == *record.order_first);
        if (observation_changed != publishing_observation)
            return StoreCommitStatus::conflict;
        if (!dispatch::typed_managed_open_payload_cas_compatible(*existing, record) ||
            !typed_state_cas_compatible(*existing, record) ||
            !typed_descriptor_cas_compatible(*existing, record)) {
            set_error(last_error_, "typed OPEN request/descriptor or state/fencing invariant changed");
            return StoreCommitStatus::conflict;
        }
        if (existing->operation_kind != record.operation_kind ||
            existing->settlement_mode != record.settlement_mode) {
            set_error(last_error_, "operation kind and settlement mode are immutable");
            return StoreCommitStatus::conflict;
        }

        if (journal_at_least_result_persisted(existing->journal_state)) {
            if (!same_result_source_tuple(*existing, record)) {
                set_error(last_error_,
                          "result source tuple is immutable after result persistence");
                return StoreCommitStatus::conflict;
            }
        } else if (existing->result_source_revision != record.result_source_revision) {
            const bool trusted_result_anchor =
                existing->result_source_revision == 0 &&
                record.result_source_revision != 0 &&
                existing->journal_state == JournalState::dispatching &&
                record.journal_state == JournalState::result_persisted &&
                existing->revision != (std::numeric_limits<std::uint64_t>::max)() &&
                record.revision == existing->revision + 1 &&
                record.result_source_revision == record.revision &&
                existing->result_payload.empty() && !record.result_payload.empty();
            if (!trusted_result_anchor) {
                set_error(last_error_, "result source anchor is immutable");
                return StoreCommitStatus::conflict;
            }
        }
    }

    const auto temp = target.wstring() + L".tmp";
    const std::filesystem::path temp_path(temp);
    DeleteFileW(temp_path.c_str());
    if (!write_file(temp_path, *bytes, last_error_))
        return StoreCommitStatus::io_error;
    if (!MoveFileExW(temp_path.c_str(), target.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        last_error_ = win32_error("MoveFileExW");
        DeleteFileW(temp_path.c_str());
        return StoreCommitStatus::io_error;
    }
#if defined(MT5BRIDGE_LEASE_TEST_HOOKS)
    if (WindowsSingleWriterLeaseTestAccess::after_commit)
        WindowsSingleWriterLeaseTestAccess::after_commit(record);
#endif
    return StoreCommitStatus::committed;
#else
    (void)record;
    (void)expected_revision;
    set_error(last_error_, "WindowsFileJournalStore requires Windows");
    return StoreCommitStatus::io_error;
#endif
}

StoreLoadResult WindowsFileJournalStore::load(const OperationKey &key) const {
#if defined(_WIN32)
    last_error_.clear();
    if (!ready_ || !key.valid()) {
        set_error(last_error_, ready_ ? "invalid operation key" : "journal store is unavailable");
        return {key.valid() ? StoreLoadStatus::io_error : StoreLoadStatus::invalid_record,
                std::nullopt};
    }

    FileLock lock(directory_ / L".journal.lock");
    if (!lock.acquired()) {
        last_error_ = lock.error();
        return {StoreLoadStatus::io_error, std::nullopt};
    }
    std::optional<OperationRecord> record;
    std::string error;
    const ReadStatus status = read_file(record_path(directory_, key), record, error);
    if (status == ReadStatus::valid && record && record->key == key)
        return {StoreLoadStatus::found, std::move(record)};
    if (status == ReadStatus::malformed) {
        set_error(last_error_, error.empty() ? "malformed journal record" : error);
        return {StoreLoadStatus::invalid_record, std::nullopt};
    }
    if (status == ReadStatus::io_error) {
        set_error(last_error_, error);
        return {StoreLoadStatus::io_error, std::nullopt};
    }
    if (status == ReadStatus::valid) {
        set_error(last_error_, "journal filename collision");
        return {StoreLoadStatus::invalid_record, std::nullopt};
    }
    return {StoreLoadStatus::not_found, std::nullopt};
#else
    (void)key;
    set_error(last_error_, "WindowsFileJournalStore requires Windows");
    return {StoreLoadStatus::io_error, std::nullopt};
#endif
}

StoreScanResult WindowsFileJournalStore::scan() const {
#if defined(_WIN32)
    last_error_.clear();
    if (!ready_) {
        set_error(last_error_, "journal store is unavailable");
        return {StoreScanStatus::io_error, {}};
    }

    FileLock lock(directory_ / L".journal.lock");
    if (!lock.acquired()) {
        last_error_ = lock.error();
        return {StoreScanStatus::io_error, {}};
    }

    std::vector<OperationRecord> records;
    try {
        for (const auto &entry : std::filesystem::directory_iterator(directory_)) {
            const auto filename = entry.path().filename().wstring();
            if (entry.path().extension() != L".bin" ||
                filename.rfind(L"op-", 0) != 0)
                continue;
            if (!entry.is_regular_file()) {
                set_error(last_error_, "journal record is not a regular file");
                return {StoreScanStatus::invalid_record, {}};
            }
            std::optional<OperationRecord> record;
            std::string error;
            const auto status = read_file(entry.path(), record, error);
            if (status == ReadStatus::malformed) {
                set_error(last_error_, error.empty() ? "malformed journal record" : error);
                return {StoreScanStatus::invalid_record, {}};
            }
            if (status != ReadStatus::valid || !record) {
                set_error(last_error_, error.empty() ? "could not read journal record" : error);
                return {StoreScanStatus::io_error, {}};
            }
            if (record_path(directory_, record->key).filename() != entry.path().filename() ||
                !record->valid()) {
                set_error(last_error_, "journal record identity or metadata mismatch");
                return {StoreScanStatus::invalid_record, {}};
            }
            records.push_back(std::move(*record));
        }
    } catch (const std::filesystem::filesystem_error &error) {
        set_error(last_error_, error.what());
        return {StoreScanStatus::io_error, {}};
    }

    std::sort(records.begin(), records.end(),
              [](const OperationRecord &left, const OperationRecord &right) {
                  return left.key < right.key;
              });
    for (std::size_t index = 1; index < records.size(); ++index) {
        if (records[index - 1].key == records[index].key) {
            set_error(last_error_, "duplicate journal operation key");
            return {StoreScanStatus::invalid_record, {}};
        }
    }
    return {StoreScanStatus::complete, std::move(records)};
#else
    set_error(last_error_, "WindowsFileJournalStore requires Windows");
    return {StoreScanStatus::io_error, {}};
#endif
}

WindowsFileBrokerReversalStore::WindowsFileBrokerReversalStore(
    std::filesystem::path directory)
    : directory_(std::move(directory)) {
#if defined(_WIN32)
    try {
        if (directory_.empty()) {
            set_error(last_error_, "broker reversal directory is empty");
            return;
        }
        const auto absolute_directory = std::filesystem::absolute(directory_);
        std::filesystem::create_directories(absolute_directory);
        if (!std::filesystem::is_directory(absolute_directory)) {
            set_error(last_error_, "broker reversal path is not a directory");
            return;
        }
        directory_ = std::filesystem::weakly_canonical(absolute_directory);
        ready_ = true;
    } catch (const std::filesystem::filesystem_error &error) {
        set_error(last_error_, error.what());
    }
#else
    (void)directory_;
    set_error(last_error_, "WindowsFileBrokerReversalStore requires Windows");
#endif
}

BrokerReversalCommitStatus WindowsFileBrokerReversalStore::commit(
    const BrokerReversalRecord &record) {
#if defined(_WIN32)
    last_error_.clear();
    if (!ready_) {
        set_error(last_error_, "broker reversal store is unavailable");
        return BrokerReversalCommitStatus::io_error;
    }
    if (!record.valid()) {
        set_error(last_error_, "invalid broker reversal record");
        return BrokerReversalCommitStatus::invalid_record;
    }
    const auto bytes = serialize_broker_reversal(record);
    if (!bytes) {
        set_error(last_error_, "broker reversal record exceeds storage limits");
        return BrokerReversalCommitStatus::invalid_record;
    }

    FileLock lock(directory_ / L".broker-reversal.lock");
    if (!lock.acquired()) {
        last_error_ = lock.error();
        return BrokerReversalCommitStatus::io_error;
    }

    const auto target = broker_reversal_path(directory_, record.key());
    std::optional<BrokerReversalRecord> existing;
    std::string read_error;
    const auto status = read_broker_reversal_file(target, existing, read_error);
    if (status == ReadStatus::malformed) {
        set_error(last_error_, "malformed broker reversal record");
        return BrokerReversalCommitStatus::invalid_record;
    }
    if (status == ReadStatus::io_error) {
        set_error(last_error_, read_error);
        return BrokerReversalCommitStatus::io_error;
    }
    if (status == ReadStatus::valid && existing) {
        if (*existing == record)
            return BrokerReversalCommitStatus::already_committed;
        return BrokerReversalCommitStatus::conflict;
    }

    const std::filesystem::path temporary(target.wstring() + L".tmp");
    DeleteFileW(temporary.c_str());
    if (!write_file(temporary, *bytes, last_error_))
        return BrokerReversalCommitStatus::io_error;
    if (!MoveFileExW(temporary.c_str(), target.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        last_error_ = win32_error("MoveFileExW(broker reversal)");
        DeleteFileW(temporary.c_str());
        return BrokerReversalCommitStatus::io_error;
    }
    return BrokerReversalCommitStatus::committed;
#else
    (void)record;
    set_error(last_error_, "WindowsFileBrokerReversalStore requires Windows");
    return BrokerReversalCommitStatus::io_error;
#endif
}

BrokerReversalLoadResult WindowsFileBrokerReversalStore::load(
    const BrokerReversalKey &key) const {
#if defined(_WIN32)
    last_error_.clear();
    if (!ready_) {
        set_error(last_error_, "broker reversal store is unavailable");
        return {BrokerReversalLoadStatus::io_error, std::nullopt};
    }
    if (!key.valid())
        return {BrokerReversalLoadStatus::invalid_record, std::nullopt};

    FileLock lock(directory_ / L".broker-reversal.lock");
    if (!lock.acquired()) {
        last_error_ = lock.error();
        return {BrokerReversalLoadStatus::io_error, std::nullopt};
    }
    std::optional<BrokerReversalRecord> record;
    std::string error;
    const auto status = read_broker_reversal_file(
        broker_reversal_path(directory_, key), record, error);
    if (status == ReadStatus::valid && record && record->key() == key)
        return {BrokerReversalLoadStatus::found, std::move(record)};
    if (status == ReadStatus::malformed) {
        set_error(last_error_, error.empty() ? "malformed broker reversal record" : error);
        return {BrokerReversalLoadStatus::invalid_record, std::nullopt};
    }
    if (status == ReadStatus::io_error) {
        set_error(last_error_, error);
        return {BrokerReversalLoadStatus::io_error, std::nullopt};
    }
    if (status == ReadStatus::valid) {
        set_error(last_error_, "broker reversal filename collision");
        return {BrokerReversalLoadStatus::invalid_record, std::nullopt};
    }
    return {BrokerReversalLoadStatus::not_found, std::nullopt};
#else
    (void)key;
    set_error(last_error_, "WindowsFileBrokerReversalStore requires Windows");
    return {BrokerReversalLoadStatus::io_error, std::nullopt};
#endif
}

BrokerReversalScanResult WindowsFileBrokerReversalStore::scan() const {
#if defined(_WIN32)
    last_error_.clear();
    if (!ready_) {
        set_error(last_error_, "broker reversal store is unavailable");
        return {BrokerReversalScanStatus::io_error, {}};
    }

    FileLock lock(directory_ / L".broker-reversal.lock");
    if (!lock.acquired()) {
        last_error_ = lock.error();
        return {BrokerReversalScanStatus::io_error, {}};
    }

    std::vector<BrokerReversalRecord> records;
    try {
        for (const auto &entry : std::filesystem::directory_iterator(directory_)) {
            const auto filename = entry.path().filename().wstring();
            if (entry.path().extension() != L".bin" ||
                filename.rfind(L"rev-", 0) != 0)
                continue;
            if (!entry.is_regular_file()) {
                set_error(last_error_, "broker reversal record is not a regular file");
                return {BrokerReversalScanStatus::invalid_record, {}};
            }
            std::optional<BrokerReversalRecord> record;
            std::string error;
            const auto status = read_broker_reversal_file(entry.path(), record, error);
            if (status == ReadStatus::malformed) {
                set_error(last_error_, error.empty() ? "malformed broker reversal record"
                                                      : error);
                return {BrokerReversalScanStatus::invalid_record, {}};
            }
            if (status != ReadStatus::valid || !record) {
                set_error(last_error_, error.empty() ? "could not read broker reversal record"
                                                      : error);
                return {BrokerReversalScanStatus::io_error, {}};
            }
            if (broker_reversal_path(directory_, record->key()).filename() !=
                    entry.path().filename() ||
                !record->valid()) {
                set_error(last_error_, "broker reversal identity or metadata mismatch");
                return {BrokerReversalScanStatus::invalid_record, {}};
            }
            records.push_back(std::move(*record));
        }
    } catch (const std::filesystem::filesystem_error &error) {
        set_error(last_error_, error.what());
        return {BrokerReversalScanStatus::io_error, {}};
    }

    std::sort(records.begin(), records.end(),
              [](const BrokerReversalRecord &left, const BrokerReversalRecord &right) {
                  return left.key() < right.key();
              });
    for (std::size_t index = 1; index < records.size(); ++index) {
        if (records[index - 1].key() == records[index].key()) {
            set_error(last_error_, "duplicate broker reversal key");
            return {BrokerReversalScanStatus::invalid_record, {}};
        }
    }
    return {BrokerReversalScanStatus::complete, std::move(records)};
#else
    set_error(last_error_, "WindowsFileBrokerReversalStore requires Windows");
    return {BrokerReversalScanStatus::io_error, {}};
#endif
}

} // namespace mt5bridge
