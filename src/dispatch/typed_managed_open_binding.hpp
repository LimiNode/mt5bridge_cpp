#pragma once

/// \file typed_managed_open_binding.hpp
/// \brief Defines historical typed OPEN bindings, never restored source authority.

#include "managed_execution_policy.hpp"
#include "managed_opening_quantity_contract.hpp"
#include <mt5bridge/dispatch/journal_types.hpp>
#include <mt5bridge/dispatch/broker_reversal_reconciliation.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace mt5bridge::dispatch {

/// \brief Typed source authority survives the worker's move to observation-only state.
/// \note Opaque records retain the original result_persisted-only B3B contract.
bool typed_open_source_available(const OperationRecord &record);

/// \brief Immutable starting point for consuming one verified opening allocation.
struct ManagedPositionTarget {
    std::uint64_t identifier = 0; ///< Stable position identity from history.
    std::uint64_t ticket = 0; ///< Current POSITION_TICKET captured before admission.
    std::uint64_t opening_result_revision = 0;
    std::uint64_t frontier_revision = 0;
    std::uint64_t evidence_digest = 0;
    std::uint64_t remaining = 0; ///< Managed nanolots before this operation.

    /// \brief No partial identity may be serialized.
    bool valid() const {
        return identifier && ticket && opening_result_revision && frontier_revision &&
               evidence_digest && remaining;
    }

    /// \brief Compares the complete evidence reference, not the digest alone.
    bool operator==(const ManagedPositionTarget &other) const {
        return identifier == other.identifier && ticket == other.ticket &&
               opening_result_revision == other.opening_result_revision &&
               frontier_revision == other.frontier_revision &&
               evidence_digest == other.evidence_digest && remaining == other.remaining;
    }
};

/// \brief Historical immutable tuple; constructing this POD grants no authority.
struct TypedManagedOpenBinding {
    OperationKey key; ///< Account and operation scope.
    std::string symbol; ///< Exact validated UTF-8 symbol.
    std::uint32_t side = 0; ///< ORDER_TYPE_BUY/SELL only.
    std::uint64_t logical_volume = 0; ///< Always interpreted with the immutable domain.
    ManagedQuantityDomain quantity_domain = ManagedQuantityDomain::whole_lots;
    BrokerVolume broker_volume; ///< Canonical numerator, scale and step.
    std::uint32_t execution_mode = 2; ///< Market only in binding v1.
    std::uint32_t filling = 0; ///< Explicit ORDER_FILLING value.
    std::optional<ManagedQuote> quote; ///< Absent in all Market versions.
    std::optional<std::uint32_t> deviation_points; ///< Never a price or a pip count.
    std::uint32_t account_margin_mode = 0; ///< Observed account policy.
    std::uint32_t account_trade_mode = 0; ///< Observed account type.
    std::uint32_t symbol_trade_mode = 0; ///< Observed allowed side policy.
    std::uint32_t order_modes = 0; ///< Observed SYMBOL_ORDER mask.
    std::uint32_t filling_modes = 0; ///< Observed SYMBOL_FILLING mask.
    std::uint64_t minimum_units = 0; ///< Canonical symbol minimum.
    std::uint64_t maximum_units = 0; ///< Canonical symbol maximum.
    std::uint64_t directional_limit_units = 0; ///< Zero is no numeric cap.
    std::string source_directory; ///< Historical anchored namespace; never opened by replay.
    std::uint64_t source_fencing_token = 0; ///< Historical epoch, not current authority.
    std::uint64_t source_runtime_generation = 0; ///< Historical process lifecycle.
    std::vector<std::uint8_t> request_json; ///< Canonical JSON retained inside payload.
    std::optional<ManagedPositionTarget> close; ///< Only version 3+ position-targeted deals.
};

/// \brief Recognizes typed-looking bytes only for blocking the raw manager seam.
/// \return True for complete/partial reserved magic; never classifies disk encoding.
bool is_typed_managed_open_payload(const std::vector<std::uint8_t> &payload);

/// \brief Formats only versioned DEAL fields deterministically, without caller overlays.
/// \param binding Valid tuple; request_json is not consumed.
/// \return Canonical JSON bytes or empty for invalid fields.
std::optional<std::vector<std::uint8_t>> canonical_managed_open_json(
    const TypedManagedOpenBinding &binding);

/// \brief Encodes a bounded valid historical tuple, not a factory value.
/// \param binding Complete tuple whose JSON must already be canonical.
/// \return Exact envelope or empty on validation failure.
std::optional<std::vector<std::uint8_t>> encode_typed_managed_open_binding(
    const TypedManagedOpenBinding &binding);

/// \brief Rejects unknown tags, noncanonical data and trailing bytes.
/// \return Historical data only; no snapshot, factory request or dispatch permit.
std::optional<TypedManagedOpenBinding> decode_typed_managed_open_binding(
    const std::vector<std::uint8_t> &payload);

/// \brief Validates explicitly typed outer key/kind/descriptor agreement.
/// \return False for malformed typed records; opaque bytes remain uninterpreted.
bool typed_managed_open_record_valid(const OperationRecord &record);

/// \brief Forbids typed byte replacement and legacy upgrade/downgrade from creation.
/// \return False when either payload is typed but the exact immutable bytes differ.
bool typed_managed_open_payload_cas_compatible(
    const OperationRecord &previous, const OperationRecord &next);

} // namespace mt5bridge::dispatch
