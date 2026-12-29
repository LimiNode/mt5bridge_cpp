#pragma once

/// \file dispatch/journal_types.hpp
/// \brief Defines durable operation identities, evidence descriptors, and journal records.

#include <mt5bridge/reconciliation/environment_consistency.hpp>
#include <mt5bridge/reconciliation/engine.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace mt5bridge {

/// \typedef TradeId
/// \brief Stable logical trade identity supplied by the managed lifecycle.
using TradeId = std::uint64_t;

/// \typedef OperationId
/// \brief Stable identity of one side-effect attempt.
using OperationId = std::uint64_t;

/// \enum OperationKind
/// \brief Identifies the durable side-effect semantics of one journal record.
enum class OperationKind : std::uint32_t {
    unspecified = 0, ///< Legacy or generic operation without managed semantics.
    open = 1,        ///< Entry operation that can increase managed exposure.
    close = 2,       ///< Exit operation that can reduce managed exposure.
    cancel = 3,      ///< Cancellation of an outstanding broker-side remainder.
};

/// \enum ManagedSettlementMode
/// \brief Selects the durable recovery contract for managed settlement.
enum class ManagedSettlementMode : std::uint32_t {
    legacy = 0,          ///< Existing journal-only settlement semantics.
    allocation_gated = 1, ///< Settlement requires allocation-backed evidence.
};

/// \enum RequestPayloadEncoding
/// \brief Identifies how durable request bytes must be interpreted.
enum class RequestPayloadEncoding : std::uint32_t {
    opaque = 0,             ///< Legacy bytes; never infer a newer authority contract.
    typed_managed_open = 1, ///< Explicit v7 typed Market OPEN binding.
    typed_managed_close = 2, ///< A typed DEAL consuming one isolated position.
    typed_managed_cancel = 3, ///< REMOVE of the proved live RETURN remainder only.
};

/// \brief Tests whether a request encoding discriminator is supported.
inline constexpr bool valid_request_payload_encoding(RequestPayloadEncoding encoding) {
    return encoding == RequestPayloadEncoding::opaque ||
           encoding == RequestPayloadEncoding::typed_managed_open ||
           encoding == RequestPayloadEncoding::typed_managed_close ||
           encoding == RequestPayloadEncoding::typed_managed_cancel;
}

/// \enum OperationState
/// \brief Durable lifecycle state of one managed operation.
enum class OperationState {
    queued,              ///< Intent exists but has not entered validation.
    prechecking,         ///< Capabilities and order_check are being evaluated.
    submitting,          ///< The side-effect call has entered its backend.
    accepted,            ///< Durable result payload contains acceptance evidence.
    reconciling,         ///< Snapshots are being used to resolve the outcome.
    partially_filled,    ///< Reconciliation proved a partial execution.
    filled,              ///< Reconciliation proved the requested execution complete.
    cancelled,           ///< The operation ended because it was cancelled.
    expired,             ///< The operation ended because its expiry was reached.
    rejected,            ///< Validation or the server rejected the operation.
    failed,              ///< The operation failed before a successful outcome.
    ambiguous,           ///< Evidence cannot uniquely attribute the outcome.
};

/// \struct ReconciliationDescriptor
/// \brief Immutable post-dispatch evidence contract retained in the journal.
///
/// The descriptor contains the pre-side-effect baseline, explicit predicates,
/// and candidate lifecycle state for a confirmed reconciliation. Fill and
/// partial-fill candidates still require a separate semantic settlement
/// proof. Deadline and event-gap hints remain owner-loop inputs and are
/// intentionally not durable evidence.
struct ReconciliationDescriptor {
    AccountKey account; ///< Immutable account scope of the operation.
    ReconciliationBaseline baseline; ///< Graph baseline captured before dispatch.
    std::vector<ReconciliationPredicate> predicates; ///< Required evidence assertions.
    OperationState settled_state = OperationState::filled; ///< Candidate state for settlement.
    std::uint64_t trade_id = 0; ///< Managed trade identity bound at persistence time.
    std::uint64_t operation_id = 0; ///< Side-effect identity bound at persistence time.
    std::uint64_t requested_volume = 0; ///< Managed logical volume requested by this slice.

    /// \brief Tests whether the descriptor is safe to persist and replay.
    /// \return True only for a valid account, baseline, predicates, and target state.
    bool valid() const {
        if (!account.valid() || !baseline.valid() || account != baseline.account() ||
            predicates.empty())
            return false;
        if (settled_state != OperationState::partially_filled &&
            settled_state != OperationState::filled &&
            settled_state != OperationState::cancelled &&
            settled_state != OperationState::expired &&
            settled_state != OperationState::rejected)
            return false;
        for (std::size_t index = 0; index < predicates.size(); ++index) {
            const auto &predicate = predicates[index];
            if (!predicate.baseline_present ||
                predicate.expected_transition == ReconciliationTransition::unspecified ||
                (predicate.ticket == 0 && predicate.correlation_id == 0))
                return false;
            const bool history =
                predicate.kind == ReconciliationPredicateKind::broker_order_present ||
                predicate.kind == ReconciliationPredicateKind::history_order_present ||
                predicate.kind == ReconciliationPredicateKind::history_order_absent ||
                predicate.kind == ReconciliationPredicateKind::history_deal_present ||
                predicate.kind == ReconciliationPredicateKind::history_deal_absent;
            const bool absence =
                predicate.kind == ReconciliationPredicateKind::active_order_absent ||
                predicate.kind == ReconciliationPredicateKind::position_absent ||
                predicate.kind == ReconciliationPredicateKind::history_order_absent ||
                predicate.kind == ReconciliationPredicateKind::history_deal_absent;
            if (predicate.ticket == 0 && absence)
                return false;
            // A broker result has no position ticket. Until the observation
            // layer can resolve deal.position_id into a position identity,
            // fail closed instead of creating an unresolvable durable contract.
            if (predicate.ticket == 0 &&
                predicate.kind == ReconciliationPredicateKind::position_present)
                return false;
            switch (predicate.kind) {
            case ReconciliationPredicateKind::active_order_present:
            case ReconciliationPredicateKind::active_order_absent:
            case ReconciliationPredicateKind::position_present:
            case ReconciliationPredicateKind::position_absent:
            case ReconciliationPredicateKind::broker_order_present:
            case ReconciliationPredicateKind::history_order_present:
            case ReconciliationPredicateKind::history_order_absent:
            case ReconciliationPredicateKind::history_deal_present:
            case ReconciliationPredicateKind::history_deal_absent:
                break;
            default:
                return false;
            }
            const bool presence = !absence;
            if ((presence &&
                 predicate.expected_transition !=
                     ReconciliationTransition::absent_to_present) ||
                (absence &&
                 predicate.expected_transition !=
                     ReconciliationTransition::present_to_absent) ||
                (predicate.expected_transition ==
                     ReconciliationTransition::absent_to_present &&
                 *predicate.baseline_present) ||
                (predicate.expected_transition ==
                     ReconciliationTransition::present_to_absent &&
                 !*predicate.baseline_present))
                return false;
            if ((!history && predicate.history_window) ||
                (history && predicate.history_window && !predicate.history_window->valid()) ||
                (absence && history && !predicate.history_window) ||
                (history && !*predicate.baseline_present && !predicate.history_window))
                return false;
            if (predicate.correlation_id != 0) {
                for (std::size_t prior = 0; prior < index; ++prior) {
                    if (predicates[prior].correlation_id == predicate.correlation_id)
                        return false;
                }
            }
        }
        return true;
    }
};

/// \struct ReconciliationBinding
/// \brief Durable single-assignment binding from client correlation to broker ticket.
struct ReconciliationBinding {
    std::uint64_t correlation_id = 0; ///< Client identity from the descriptor.
    std::uint64_t broker_ticket = 0; ///< Ticket supplied by a validated result.

    /// \brief Tests whether both identity components are usable.
    /// \return True only for a non-zero correlation and broker ticket.
    bool valid() const { return correlation_id != 0 && broker_ticket != 0; }

    /// \brief Compares two bindings for idempotent replay.
    /// \param other Binding to compare.
    /// \return True when both identities match exactly.
    bool operator==(const ReconciliationBinding &other) const {
        return correlation_id == other.correlation_id &&
               broker_ticket == other.broker_ticket;
    }
};

/// \brief Tests whether every unknown predicate has one durable ticket binding.
/// \param descriptor Descriptor whose result-derived identities are required.
/// \param bindings Candidate bindings extracted from one broker result.
/// \return True only when the binding set is complete for the descriptor.
inline bool descriptor_bindings_complete(
    const ReconciliationDescriptor &descriptor,
    const std::vector<ReconciliationBinding> &bindings) {
    std::size_t required = 0;
    for (const auto &predicate : descriptor.predicates) {
        if (predicate.ticket == 0)
            ++required;
    }
    return required == bindings.size();
}

/// \enum JournalState
/// \brief Durable write-ahead state around the future side effect.
enum class JournalState {
    created,                 ///< Operation intent has been durably created.
    prechecked,              ///< Advisory checks have been durably recorded.
    dispatch_intent_persisted, ///< Request payload is ready for admission.
    dispatching,             ///< Non-resendable may-have-been-sent barrier.
    result_persisted,        ///< Raw backend result is durably recorded.
    reconciling,             ///< Snapshot reconciliation is in progress.
};

/// \brief Tests whether a value is a defined operation lifecycle state.
/// \param state Candidate operation state, possibly recovered from storage.
/// \return True only for a known enumerator.
constexpr bool valid_operation_state(OperationState state) {
    switch (state) {
    case OperationState::queued:
    case OperationState::prechecking:
    case OperationState::submitting:
    case OperationState::accepted:
    case OperationState::reconciling:
    case OperationState::partially_filled:
    case OperationState::filled:
    case OperationState::cancelled:
    case OperationState::expired:
    case OperationState::rejected:
    case OperationState::failed:
    case OperationState::ambiguous:
        return true;
    }
    return false;
}

/// \brief Tests whether a value is a defined durable operation kind.
/// \param kind Candidate operation kind, possibly recovered from storage.
/// \return True only for a known enumerator.
constexpr bool valid_operation_kind(OperationKind kind) {
    return kind == OperationKind::unspecified || kind == OperationKind::open ||
           kind == OperationKind::close || kind == OperationKind::cancel;
}

/// \brief Tests whether a value is a defined managed settlement mode.
/// \param mode Candidate mode, possibly recovered from storage.
/// \return True only for known mode values.
constexpr bool valid_managed_settlement_mode(ManagedSettlementMode mode) {
    return mode == ManagedSettlementMode::legacy ||
           mode == ManagedSettlementMode::allocation_gated;
}

/// \brief Tests whether a mode is legal for an operation kind.
/// \param kind Durable operation kind.
/// \param mode Durable settlement mode.
/// \return True when the mode and operation semantics are compatible.
constexpr bool valid_managed_settlement_mode_for_operation(
    OperationKind kind, ManagedSettlementMode mode) {
    return valid_managed_settlement_mode(mode) &&
           (mode == ManagedSettlementMode::legacy || kind == OperationKind::close);
}

/// \brief Tests whether a value is a defined write-ahead journal state.
/// \param state Candidate journal state, possibly recovered from storage.
/// \return True only for a known enumerator.
constexpr bool valid_journal_state(JournalState state) {
    switch (state) {
    case JournalState::created:
    case JournalState::prechecked:
    case JournalState::dispatch_intent_persisted:
    case JournalState::dispatching:
    case JournalState::result_persisted:
    case JournalState::reconciling:
        return true;
    }
    return false;
}

/// \brief Tests whether a journal state is at or beyond the dispatch barrier.
/// \param state Candidate journal state.
/// \return True for `dispatching`, `result_persisted`, or `reconciling`.
constexpr bool journal_at_least_dispatching(JournalState state) {
    return state == JournalState::dispatching ||
           state == JournalState::result_persisted ||
           state == JournalState::reconciling;
}

/// \brief Tests whether a journal state follows durable result persistence.
/// \param state Candidate journal state.
/// \return True for `result_persisted` or `reconciling`.
constexpr bool journal_at_least_result_persisted(JournalState state) {
    return state == JournalState::result_persisted ||
           state == JournalState::reconciling;
}

/// \brief Tests whether a journal transition requires prechecking.
/// \param state Candidate next journal state.
/// \return True for the prechecking-to-dispatching transition segment.
constexpr bool journal_requires_prechecking(JournalState state) {
    return state == JournalState::prechecked ||
           state == JournalState::dispatch_intent_persisted ||
           state == JournalState::dispatching;
}

/// \brief Tests whether journal and operation state form a recoverable pair.
/// \param journal_state Durable write-ahead state.
/// \param operation_state Canonical managed-operation state.
/// \return True only for combinations admitted by the staged lifecycle.
constexpr bool valid_state_pair(JournalState journal_state,
                                OperationState operation_state);

/// \struct OperationKey
/// \brief Account-scoped identity used to address one journal operation.
struct OperationKey {
    AccountKey account; ///< Immutable terminal identity.
    TradeId trade_id = 0; ///< Managed logical trade identity.
    OperationId operation_id = 0; ///< One side-effect attempt identity.

    /// \brief Tests whether every identity component is usable.
    /// \return True when the account and both IDs are non-zero/valid.
    bool valid() const {
        return account.valid() && trade_id != 0 && operation_id != 0;
    }

    /// \brief Compares two operation keys for exact identity.
    /// \param other Key to compare.
    /// \return True when account and managed IDs match.
    bool operator==(const OperationKey &other) const {
        return account == other.account && trade_id == other.trade_id &&
               operation_id == other.operation_id;
    }

    /// \brief Compares two operation keys for inequality.
    /// \param other Key to compare.
    /// \return True when any identity component differs.
    bool operator!=(const OperationKey &other) const { return !(*this == other); }

    /// \brief Orders operation keys for deterministic journal storage.
    /// \param other Key to compare.
    /// \return True when this key sorts before `other`.
    bool operator<(const OperationKey &other) const {
        if (account.server != other.account.server)
            return account.server < other.account.server;
        if (account.login != other.account.login)
            return account.login < other.account.login;
        if (trade_id != other.trade_id)
            return trade_id < other.trade_id;
        return operation_id < other.operation_id;
    }
};

/// \brief One consumed exit in a position-targeted operation's cumulative settlement.
struct ManagedExitDeal {
    std::uint64_t ticket = 0;
    std::uint64_t nanolots = 0;
    std::int64_t time_msc = 0;

    /// \brief Historical replay must preserve the identity, amount and execution time.
    bool operator==(const ManagedExitDeal &other) const {
        return ticket == other.ticket && nanolots == other.nanolots && time_msc == other.time_msc;
    }
};

/// \brief Bounds each typed CLOSE journal extension before allocation.
inline constexpr std::size_t kMaxManagedExitDeals = 4096;

/// \brief V11 typed OPEN: only the order ticket came from the immutable receipt.
enum class OpeningObservationKind : std::uint32_t {
    waiting = 0, execution = 1, cancelled = 2, expired = 3
};

/// \brief One observed OPEN execution. A witness can veto a conclusion, never grant ownership.
struct OpeningDealWitness {
    std::uint64_t ticket = 0;
    std::uint64_t position = 0;
    std::uint64_t nanolots = 0;
    std::int64_t time_msc = 0;

    /// \brief Re-observation must reproduce the whole identity and exact amount.
    bool operator==(const OpeningDealWitness &other) const {
        return ticket == other.ticket && position == other.position &&
               nanolots == other.nanolots && time_msc == other.time_msc;
    }
};

/// \brief Bound the v12 extension before allocating memory for untrusted records.
inline constexpr std::size_t kMaxOpeningWitnesses = 4096;

/// \brief One append-only correlation from complete history, not a result binding.
struct OpeningObservation {
    OpeningObservationKind kind = OpeningObservationKind::waiting;
    std::uint64_t deal = 0;
    std::uint64_t position = 0;
    std::uint64_t nanolots = 0;
    std::int64_t setup_msc = 0;
    std::int64_t time_msc = 0; ///< Anchor deal time or no-fill order completion.
    std::vector<OpeningDealWitness> witnesses{}; ///< V12, sorted by ticket. Not settled volume.
    bool observing = false; ///< A prior reader may have stopped before it could record a deal.

    /// \brief No amount, ticket or timestamp may be substituted after publication.
    bool operator==(const OpeningObservation &other) const {
        return kind == other.kind && deal == other.deal && position == other.position &&
               nanolots == other.nanolots && setup_msc == other.setup_msc &&
               time_msc == other.time_msc && witnesses == other.witnesses && observing == other.observing;
    }

    /// \brief Positive terminal history, never inferred from disappearance.
    bool terminal_empty() const {
        return kind == OpeningObservationKind::cancelled || kind == OpeningObservationKind::expired;
    }

    /// \brief A terminal receipt is not evidence of flatness after an interrupted or contradictory read.
    bool disputed_zero() const {
        return terminal_empty() && (observing || !witnesses.empty());
    }

    /// \brief A later complete image must include all prior deals, not just the same sum.
    bool retains(const OpeningObservation &prior) const {
        auto it = witnesses.begin();
        for (const auto &seen : prior.witnesses) {
            while (it != witnesses.end() && it->ticket < seen.ticket)
                ++it;
            if (it == witnesses.end() || !(*it == seen))
                return false;
        }
        return true;
    }
};

/// \struct OperationRecord
/// \brief Durable operation intent and lifecycle state.
struct OperationRecord {
    OperationKey key; ///< Immutable account and managed-operation identity.
    OperationKind operation_kind = OperationKind::unspecified; ///< Durable side-effect kind.
    ManagedSettlementMode settlement_mode = ManagedSettlementMode::legacy;
    ///< Immutable recovery discriminator; old records decode as `legacy`.
    std::vector<std::uint8_t> request_payload; ///< Exact bytes interpreted by request_encoding.
    RequestPayloadEncoding request_encoding = RequestPayloadEncoding::opaque;
    ///< Explicit durable encoding; v1-v6 records always decode as `opaque`.
    std::vector<std::uint8_t> result_payload; ///< Opaque backend result, when persisted.
    OperationState operation_state = OperationState::queued; ///< Managed lifecycle state.
    JournalState journal_state = JournalState::created; ///< Write-ahead state.
    std::uint64_t revision = 0; ///< Monotonic journal revision for this record.
    /// Immutable revision at which the trusted broker result was persisted.
    /// Zero is retained only for legacy records written before this field.
    std::uint64_t result_source_revision = 0;
    std::uint64_t fencing_token = 0; ///< Writer token committed at dispatching.
    std::optional<ReconciliationDescriptor>
        reconciliation_descriptor; ///< Durable post-dispatch evidence contract.
    std::vector<ReconciliationBinding>
        reconciliation_bindings; ///< Durable broker identities derived from result evidence.
    std::uint64_t settled_volume = 0; ///< Authoritative managed volume proved by settlement.
    bool remainder_final = false; ///< Terminal partial: unfilled quantity cannot execute.
    std::vector<ManagedExitDeal> exit_deals; ///< Complete sorted cumulative CLOSE evidence.
    std::optional<OpeningObservation> order_first; ///< Absent in journal v1-v10.

    /// \brief A working correlation only. Never serialize it as part of the receipt.
    std::vector<ReconciliationBinding> observation_bindings() const {
        auto bindings = reconciliation_bindings;
        if (order_first && deal_anchor())
            bindings.push_back({2, deal_anchor()});
        return bindings;
    }

    /// \brief Typed DEAL anchor from the receipt or an independently proved execution.
    std::uint64_t deal_anchor() const {
        if (order_first)
            return reconciliation_bindings.size() == 1 &&
                   order_first->kind == OpeningObservationKind::execution ? order_first->deal : 0;
        return reconciliation_bindings.size() == 2 && reconciliation_bindings[1].correlation_id == 2
            ? reconciliation_bindings[1].broker_ticket : 0;
    }

    /// \brief Narrow exception to complete result bindings for an order-only OPEN.
    bool valid_order_first() const {
        if (!order_first || request_encoding != RequestPayloadEncoding::typed_managed_open ||
            operation_kind != OperationKind::open || key.operation_id != 1 ||
            !result_source_revision || !reconciliation_descriptor ||
            !reconciliation_descriptor->requested_volume ||
            reconciliation_descriptor->settled_state != OperationState::filled ||
            reconciliation_bindings.size() != 1 || reconciliation_bindings[0].correlation_id != 1)
            return false;
        const auto &p = reconciliation_descriptor->predicates;
        if (p.size() != 2 || p[0].ticket || p[1].ticket ||
            p[0].correlation_id != 1 || p[1].correlation_id != 2 ||
            (p[0].kind != ReconciliationPredicateKind::broker_order_present &&
             p[0].kind != ReconciliationPredicateKind::history_order_present) ||
            p[1].kind != ReconciliationPredicateKind::history_deal_present ||
            !p[0].history_window || !p[1].history_window ||
            p[0].history_window->from_msc != p[1].history_window->from_msc ||
            p[0].history_window->to_msc != p[1].history_window->to_msc)
            return false;
        const auto &proof = *order_first;
        if (proof.observing && !proof.terminal_empty() && (proof.kind != OpeningObservationKind::waiting ||
            operation_state != OperationState::reconciling ||
            journal_state != JournalState::reconciling || revision <= result_source_revision))
            return false;
        if (!proof.witnesses.empty()) {
            if ((proof.terminal_empty() && proof.observing) || proof.witnesses.size() > kMaxOpeningWitnesses ||
                revision <= result_source_revision || journal_state != JournalState::reconciling)
                return false;
            std::uint64_t prior = 0;
            auto remaining = settled_volume ? settled_volume : reconciliation_descriptor->requested_volume;
            bool anchored = false;
            for (const auto &seen : proof.witnesses) {
                if (seen.ticket <= prior || seen.ticket == reconciliation_bindings[0].broker_ticket ||
                    !seen.position || seen.position != proof.witnesses.front().position ||
                    !seen.nanolots || seen.nanolots > remaining || seen.time_msc <= 0 ||
                    seen.time_msc < p[0].history_window->from_msc)
                    return false;
                prior = seen.ticket;
                remaining -= seen.nanolots;
                if (proof.kind == OpeningObservationKind::execution) {
                    if (seen.position != proof.position || seen.time_msc < proof.time_msc ||
                        (seen.time_msc == proof.time_msc && seen.ticket < proof.deal))
                        return false;
                    if (seen.ticket == proof.deal)
                        anchored = seen.nanolots == proof.nanolots && seen.time_msc == proof.time_msc;
                }
            }
            if (proof.kind == OpeningObservationKind::execution && !anchored)
                return false;
        }
        if (proof.kind == OpeningObservationKind::waiting)
            return !proof.deal && !proof.position && !proof.nanolots &&
                   !proof.setup_msc && !proof.time_msc && !settled_volume &&
                   (proof.witnesses.empty() || operation_state == OperationState::reconciling) &&
                   (operation_state == OperationState::submitting ||
                    operation_state == OperationState::accepted ||
                    operation_state == OperationState::reconciling);
        if (journal_state != JournalState::reconciling || revision <= result_source_revision ||
            proof.setup_msc <= 0 || proof.setup_msc < p[0].history_window->from_msc ||
            proof.setup_msc > p[0].history_window->to_msc || proof.time_msc < proof.setup_msc)
            return false;
        if (proof.terminal_empty())
            return !proof.deal && !proof.position && !proof.nanolots && !settled_volume &&
                   operation_state == (proof.kind == OpeningObservationKind::expired
                                           ? OperationState::expired : OperationState::cancelled);
        return proof.kind == OpeningObservationKind::execution && proof.deal &&
               proof.deal != reconciliation_bindings[0].broker_ticket && proof.position && proof.nanolots &&
               proof.nanolots <= reconciliation_descriptor->requested_volume &&
               (!settled_volume || proof.nanolots <= settled_volume) &&
               (operation_state == OperationState::reconciling ||
                operation_state == OperationState::partially_filled ||
                operation_state == OperationState::filled || operation_state == OperationState::ambiguous);
    }

    /// \brief Tests whether the record can be persisted or recovered safely.
    /// \return True when identity, payload, state pair, revision, and fencing agree.
    bool valid() const {
        if (!key.valid() || !valid_operation_kind(operation_kind) ||
            !valid_managed_settlement_mode_for_operation(operation_kind, settlement_mode) ||
            request_payload.empty() || revision == 0 ||
            !valid_request_payload_encoding(request_encoding) ||
            (request_encoding == RequestPayloadEncoding::typed_managed_open &&
             (operation_kind != OperationKind::open ||
              settlement_mode != ManagedSettlementMode::legacy)) ||
            (request_encoding == RequestPayloadEncoding::typed_managed_cancel &&
             (operation_kind != OperationKind::cancel ||
              settlement_mode != ManagedSettlementMode::legacy || !reconciliation_bindings.empty())) ||
            !valid_operation_state(operation_state) || !valid_journal_state(journal_state))
            return false;
        if (request_encoding == RequestPayloadEncoding::typed_managed_close) {
            if (operation_kind != OperationKind::close || settlement_mode != ManagedSettlementMode::legacy ||
                exit_deals.size() > kMaxManagedExitDeals)
                return false;
            std::uint64_t total = 0;
            std::uint64_t previous = 0;
            for (const auto &deal : exit_deals) {
                if (deal.ticket <= previous || !deal.nanolots || deal.time_msc <= 0 ||
                    deal.nanolots > settled_volume - total)
                    return false;
                previous = deal.ticket;
                total += deal.nanolots;
            }
            if (total != settled_volume)
                return false;
        } else if (!exit_deals.empty()) {
            return false;
        }
        if (!valid_state_pair(journal_state, operation_state))
            return false;
        if (request_encoding == RequestPayloadEncoding::opaque && reconciliation_descriptor) {
            for (const auto &predicate : reconciliation_descriptor->predicates)
                if (predicate.kind == ReconciliationPredicateKind::broker_order_present)
                    return false;
        }
        if (remainder_final &&
            (request_encoding == RequestPayloadEncoding::opaque ||
             operation_state != OperationState::partially_filled || !settled_volume ||
             journal_state != JournalState::reconciling || result_payload.empty() ||
             reconciliation_bindings.empty()))
            return false;
        if (reconciliation_descriptor &&
            (!reconciliation_descriptor->valid() ||
             reconciliation_descriptor->account != key.account ||
             (reconciliation_descriptor->trade_id != 0 &&
              reconciliation_descriptor->trade_id != key.trade_id) ||
             (reconciliation_descriptor->operation_id != 0 &&
              reconciliation_descriptor->operation_id != key.operation_id)))
            return false;
        if (reconciliation_descriptor &&
            reconciliation_descriptor->requested_volume != 0 &&
            settled_volume != 0 &&
            settled_volume > reconciliation_descriptor->requested_volume)
            return false;
        if (settled_volume != 0 &&
            ((operation_kind != OperationKind::open &&
              operation_kind != OperationKind::close) ||
             (operation_state != OperationState::partially_filled &&
              operation_state != OperationState::filled)))
            return false;
        if (operation_kind == OperationKind::cancel &&
            (operation_state == OperationState::partially_filled ||
             operation_state == OperationState::filled))
            return false;
        if (reconciliation_descriptor &&
            reconciliation_descriptor->requested_volume != 0 &&
            (operation_state == OperationState::partially_filled ||
             operation_state == OperationState::filled) &&
            settled_volume == 0)
            return false;
        if (operation_state == OperationState::partially_filled &&
            reconciliation_descriptor &&
            reconciliation_descriptor->requested_volume != 0 &&
            settled_volume >= reconciliation_descriptor->requested_volume)
            return false;
        if (operation_state == OperationState::filled &&
            reconciliation_descriptor &&
            reconciliation_descriptor->requested_volume != 0 &&
            settled_volume != reconciliation_descriptor->requested_volume)
            return false;
        if (journal_at_least_dispatching(journal_state) &&
            (!reconciliation_descriptor || reconciliation_descriptor->trade_id == 0 ||
             reconciliation_descriptor->operation_id == 0 ||
             reconciliation_descriptor->trade_id != key.trade_id ||
             reconciliation_descriptor->operation_id != key.operation_id))
            return false;
        if (!journal_at_least_result_persisted(journal_state) && !result_payload.empty())
            return false;
        if (journal_state == JournalState::result_persisted && result_payload.empty())
            return false;
        if (result_source_revision != 0 &&
            (!journal_at_least_result_persisted(journal_state) ||
             result_source_revision > revision))
            return false;
        if (operation_state == OperationState::accepted && result_payload.empty())
            return false;
        if (!reconciliation_bindings.empty()) {
            if (!reconciliation_descriptor ||
                !journal_at_least_result_persisted(journal_state) ||
                result_payload.empty())
                return false;
            for (std::size_t index = 0; index < reconciliation_bindings.size(); ++index) {
                const auto &binding = reconciliation_bindings[index];
                if (!binding.valid())
                    return false;
                for (std::size_t prior = 0; prior < index; ++prior) {
                    if (reconciliation_bindings[prior].correlation_id ==
                            binding.correlation_id ||
                        reconciliation_bindings[prior].broker_ticket == binding.broker_ticket)
                        return false;
                }
                const auto predicate = std::find_if(
                    reconciliation_descriptor->predicates.begin(),
                    reconciliation_descriptor->predicates.end(),
                    [&binding](const auto &candidate) {
                        return candidate.correlation_id == binding.correlation_id;
                    });
                if (predicate == reconciliation_descriptor->predicates.end() ||
                    predicate->ticket != 0)
                    return false;
            }
        }
        if (order_first && !valid_order_first())
            return false;
        if (!order_first && reconciliation_descriptor &&
            journal_at_least_result_persisted(journal_state) &&
            !(journal_state == JournalState::result_persisted &&
              operation_state == OperationState::rejected) &&
            !descriptor_bindings_complete(*reconciliation_descriptor,
                                          reconciliation_bindings))
            return false;
        if (!journal_at_least_dispatching(journal_state))
            return fencing_token == 0;
        return fencing_token != 0;
    }
};

constexpr bool valid_state_pair(JournalState journal_state,
                                OperationState operation_state) {
    switch (journal_state) {
    case JournalState::created:
        return operation_state == OperationState::queued ||
               operation_state == OperationState::prechecking ||
               operation_state == OperationState::rejected ||
               operation_state == OperationState::failed;
    case JournalState::prechecked:
        return operation_state == OperationState::prechecking ||
               operation_state == OperationState::rejected ||
               operation_state == OperationState::failed;
    case JournalState::dispatch_intent_persisted:
        return operation_state == OperationState::prechecking;
    case JournalState::dispatching:
        return operation_state == OperationState::prechecking ||
               operation_state == OperationState::submitting ||
               operation_state == OperationState::reconciling ||
               operation_state == OperationState::ambiguous;
    case JournalState::result_persisted:
        return operation_state == OperationState::submitting ||
               operation_state == OperationState::accepted ||
               operation_state == OperationState::rejected ||
               operation_state == OperationState::reconciling ||
               operation_state == OperationState::ambiguous;
    case JournalState::reconciling:
        return operation_state == OperationState::prechecking ||
               operation_state == OperationState::submitting ||
               operation_state == OperationState::accepted ||
               operation_state == OperationState::reconciling ||
               operation_state == OperationState::partially_filled ||
               operation_state == OperationState::filled ||
               operation_state == OperationState::cancelled ||
               operation_state == OperationState::expired ||
               operation_state == OperationState::rejected ||
               operation_state == OperationState::ambiguous;
    }
    return false;
}

} // namespace mt5bridge
