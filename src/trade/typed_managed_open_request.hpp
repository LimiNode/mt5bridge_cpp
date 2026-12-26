#pragma once

/// \file typed_managed_open_request.hpp
/// \brief Creates private canonical requests without owner integration or dispatch.

#include "managed_open_capability_collector.hpp"
#include "typed_managed_open_binding.hpp"
#include "typed_managed_open_validation.hpp"
#include <mt5bridge/dispatch/journal.hpp>

#include <optional>
#include <utility>

#if defined(MT5BRIDGE_INTERNAL_TESTING)
#define MT5BRIDGE_TYPED_OPEN_TEST_API MT5BRIDGE_EXPORT
#else
#define MT5BRIDGE_TYPED_OPEN_TEST_API
#endif

namespace mt5bridge::trade {

/// \brief Factory/replay decisions, none of which creates a dispatch permit.
enum class TypedManagedOpenRequestStatus {
    created, ///< Source-checked canonical factory value, not durable yet.
    invalid_intent, ///< Desired identity/quantity/policy is inconsistent.
    source_not_current, ///< Lease namespace, epoch, runtime or age changed.
    exposure_blocked, ///< Any requested-symbol position or active order exists.
    python_decode_failed, ///< Actual common Python decoder rejected the request.
    invalid_binding, ///< Malformed/legacy/mismatched historical tuple.
    capabilities_changed, ///< Fresh source differs from retained policy/domain.
    not_dispatchable, ///< A pre-barrier terminal lifecycle cannot be reactivated.
    pre_dispatch_match, ///< Historical tuple matches fresh source; not admission.
    reconcile_only, ///< At/past barrier, never permission to send again.
};

class CanonicalManagedOpenRequest;
struct TypedManagedOpenRequestResult;

/// \brief Joins typed intent to fresh runtime source and checks actual Python decoding.
/// \param key Account/trade/operation identity to retain immutably.
/// \param intent Whole-lot BUY/SELL with explicit FOK/IOC; no JSON input.
/// \param snapshot Sealed runtime-created capabilities for the exact symbol.
/// \param lease Real account lease; call before acquiring runtime lane/GIL.
/// \return Sealed request or explicit failure, without journal writes or sends.
MT5BRIDGE_TYPED_OPEN_TEST_API TypedManagedOpenRequestResult make_typed_managed_open_request(
    const OperationKey &key, const dispatch::TypedManagedOpenIntent &intent,
    const ManagedOpenCapabilitySnapshot &snapshot, const WindowsSingleWriterLease &lease);

/// \brief Immutable process-local factory value, never reconstructed by binary decoding.
class CanonicalManagedOpenRequest {
public:
    /// \brief Returns immutable historical fields; copying them does not copy authority.
    const dispatch::TypedManagedOpenBinding &binding() const { return binding_; }
    /// \brief Returns the versioned envelope retained in the existing journal.
    const std::vector<std::uint8_t> &payload() const { return payload_; }
    /// \brief Returns source used to create this value; its age continues to advance.
    const ManagedOpenCapabilitySnapshot &source() const { return source_; }

private:
    friend class ManagedSession;

    /// \brief Only the lease-owning session may supply a verified reduction target.
    static TypedManagedOpenRequestResult create(
        const OperationKey &key, const dispatch::TypedManagedOpenIntent &intent,
        const ManagedOpenCapabilitySnapshot &snapshot, const WindowsSingleWriterLease &lease,
        std::optional<dispatch::ManagedPositionTarget> close,
        std::optional<dispatch::ManagedRemainderTarget> cancel = std::nullopt);

    CanonicalManagedOpenRequest(dispatch::TypedManagedOpenBinding binding,
                               std::vector<std::uint8_t> payload,
                               ManagedOpenCapabilitySnapshot source)
        : binding_(std::move(binding)), payload_(std::move(payload)), source_(std::move(source)) {}
    dispatch::TypedManagedOpenBinding binding_;
    std::vector<std::uint8_t> payload_;
    ManagedOpenCapabilitySnapshot source_;
    friend MT5BRIDGE_TYPED_OPEN_TEST_API TypedManagedOpenRequestResult
    make_typed_managed_open_request(const OperationKey &, const dispatch::TypedManagedOpenIntent &,
                                   const ManagedOpenCapabilitySnapshot &,
                                   const WindowsSingleWriterLease &);
};

/// \brief Result carries authority only when the actual factory constructed request.
struct TypedManagedOpenRequestResult {
    TypedManagedOpenRequestStatus status; ///< Explicit decision.
    std::optional<CanonicalManagedOpenRequest> request; ///< Present only on created.
};

/// \brief Persists only a new queued/created operation through OperationJournal.
/// \param store Existing journal in the same stable lease namespace.
/// \param request Sealed still-current factory request, never caller JSON/POD.
/// \param lease Concrete account lease retained across the durable create.
/// \return Accepted creation or explicit conflict; duplicates never grant resend.
/// \note No descriptor/admission/manager integration; partial preparation stays blocked.
MT5BRIDGE_TYPED_OPEN_TEST_API JournalMutationResult persist_typed_managed_open_request(
    WindowsFileJournalStore &store, const CanonicalManagedOpenRequest &request,
    const WindowsSingleWriterLease &lease);

/// \brief Compares a historical record with fresh source without rewriting/re-authorizing it.
/// \param record Existing immutable journal tuple; legacy is rejected, never upgraded.
/// \param snapshot Newly collected source in the concrete lease scope.
/// \param lease Real account lease; call before acquiring runtime lane/GIL.
/// \return Pre-dispatch match or reconcile-only; neither creates a factory value/permit.
MT5BRIDGE_TYPED_OPEN_TEST_API TypedManagedOpenRequestStatus revalidate_typed_managed_open_record(
    const OperationRecord &record, const ManagedOpenCapabilitySnapshot &snapshot,
    const WindowsSingleWriterLease &lease);

namespace detail {
/// \brief Enters existing runtime admission/GIL and runs the shared transport decoder only.
/// \param record Typed record whose JSON round-trip must match canonical fields.
/// \param generation Runtime generation of its sealed source.
/// \return True when the actual Python mapping is exact; never calls order_send.
bool typed_managed_open_decodes_in_runtime(const OperationRecord &record,
                                         std::uint64_t generation);
} // namespace detail
} // namespace mt5bridge::trade

#undef MT5BRIDGE_TYPED_OPEN_TEST_API
