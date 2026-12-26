#pragma once

/// \file typed_managed_open_validation.hpp
/// \brief Checks supplied OPEN quantities and policy without granting authority.

#include "managed_execution_policy.hpp"
#include "managed_opening_quantity_contract.hpp"
#include <mt5bridge/dispatch/broker_reversal_reconciliation.hpp>
#include <mt5bridge/reconciliation/graph.hpp>
#include <mt5bridge/trade/symbol.h>

#include <cstdint>
#include <optional>
#include <string>

namespace mt5bridge::dispatch {

/// \brief The only order sides representable by the narrow OPEN intent.
enum class ManagedOpenSide { unspecified = -1, buy = 0, sell = 1 };

/// \brief Desired OPEN in an explicit unit domain, not dispatch authority.
struct TypedManagedOpenIntent {
    AccountKey account; ///< Desired server/login scope.
    std::string symbol; ///< Exact, bounded UTF-8 symbol identity.
    ManagedOpenSide side = ManagedOpenSide::unspecified; ///< Required direction.
    std::uint64_t logical_volume = 0; ///< Exact units of quantity_domain.
    ManagedOpenFilling filling = ManagedOpenFilling::unspecified; ///< No default.
    ManagedQuantityDomain quantity_domain = ManagedQuantityDomain::whole_lots;
    ManagedExecution execution = ManagedExecution::market; ///< Expected mode; never auto-selected.
    std::optional<std::uint32_t> deviation_points; ///< Explicit zero differs from absent.
};

/// \brief Unauthenticated inputs used only for pure consistency checks.
/// \warning Every field can be caller-authored. This is not a runtime snapshot,
/// ownership proof, evidence of a pure opening, or a fresh environment proof.
struct SuppliedManagedOpenMetadata {
    Mt5AccountInfo account{}; ///< Supplied account identity and permissions.
    AccountKey symbol_account; ///< Claimed account scope of symbol metadata.
    Mt5SymbolCapabilities symbol{}; ///< Supplied symbol policy and limits.
    BrokerVolumeNormalization normalization; ///< Explicit decimal step domain.
    std::optional<ManagedQuote> quote; ///< Supplied only for priced execution.
    std::optional<double> directional_volume; ///< Claimed complete same-side
        ///< positions/orders aggregate in lots; required for a positive limit.
};

/// \brief Pure-validation outcomes, none of which authorizes preparation/send.
enum class ManagedOpenValidationStatus {
    candidate,                 ///< Consistent supplied values only.
    invalid_intent,            ///< Invalid identity, side, filling or zero units.
    account_mismatch,          ///< Missing or inconsistent account identities.
    permission_denied,         ///< Missing or denied account trading permission.
    invalid_symbol,            ///< Missing/mismatched/badly encoded symbol.
    unsupported_policy,        ///< Unknown/missing or unsupported symbol policy.
    invalid_quantity,          ///< Invalid domain, bounds, alignment or precision.
    incomplete_directional_volume, ///< Positive limit lacks a supplied aggregate.
    volume_limit_exceeded,     ///< Request plus supplied aggregate exceeds limit.
};

/// \brief Copyable numeric candidate, deliberately not sealed or authoritative.
/// \note Editing or constructing this value cannot grant any capability. It has
/// no request JSON, journal binding, DispatchPermit or implicit OPEN admission.
struct ManagedOpenCandidate {
    TypedManagedOpenIntent intent; ///< Retained desired values, not source proof.
    BrokerVolume broker_volume; ///< Canonical volume/step conversion.
};

/// \brief Returns either a numeric candidate or a precise validation failure.
struct ManagedOpenValidationResult {
    ManagedOpenValidationStatus status; ///< Pure-validation decision.
    std::optional<ManagedOpenCandidate> candidate; ///< Present only on success.
};

/// \brief Validates supplied BUY/SELL policy and quantities without runtime authority.
/// \param intent Desired quantity and explicit policy.
/// \param supplied Unauthenticated account/symbol/aggregate values.
/// \param kind Determines direction restrictions only. No target authority is granted.
/// \return Consistent candidate or rejection; no durable or broker side effects.
/// \warning Does not check lease/freshness, netting exposure, sessions, source
/// authority or Python decoding. The separate runtime-owned factory supplies
/// sealed observations and performs those additional checks; this helper alone
/// never constructs an authoritative request.
ManagedOpenValidationResult validate_typed_managed_open(
    const TypedManagedOpenIntent &intent,
    const SuppliedManagedOpenMetadata &supplied, OperationKind kind = OperationKind::open);

} // namespace mt5bridge::dispatch
