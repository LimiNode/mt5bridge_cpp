#pragma once

/// \file managed_execution_policy.hpp
/// \brief Shared DEAL policy for desired values, canonical bytes and replay.

#include <mt5bridge/dispatch/journal_types.hpp>

#include <cmath>
#include <cstdint>
#include <optional>

namespace mt5bridge::dispatch {

/// \brief Exact SYMBOL_TRADE_EXECUTION values, not the symbol filling mask.
enum class ManagedExecution : std::uint32_t { request = 0, instant = 1, market = 2, exchange = 3 };

/// \brief Explicit ORDER_FILLING values; unspecified is never a broker default.
enum class ManagedOpenFilling { unspecified = -1, fok = 0, ioc = 1, return_order = 2 };

/// \brief A point-in-time tick, obtained for the exact requested symbol.
struct ManagedQuote {
    double bid = 0;
    double ask = 0;
    std::uint64_t time_msc = 0;

    /// \brief Historical structural check; freshness belongs to runtime admission.
    bool valid() const {
        return time_msc && std::isfinite(bid) && std::isfinite(ask) && bid > 0 && ask >= bid;
    }
};

/// \brief LONGONLY/SHORTONLY constrain new exposure, not the offsetting side of an exit.
/// \note The caller must independently prove the exact CLOSE or REMOVE target.
inline bool symbol_permits(std::uint32_t mode, std::uint32_t side, OperationKind kind) {
    if (mode == 0 || mode > 4 || side > 1)
        return false;
    if (kind == OperationKind::close || kind == OperationKind::cancel)
        return true;
    return kind == OperationKind::open &&
           (mode == 4 || (mode == 1 && side == 0) || (mode == 2 && side == 1));
}

/// \brief Checks policies shared between the validator and the historical decoder.
/// \note Do not infer ORDER_FILLING_RETURN from SYMBOL_FILLING_BOC (bit 2).
inline bool valid_deal_policy(std::uint32_t mode, std::uint32_t filling,
                              std::uint32_t mask, bool has_deviation) {
    if ((mask & ~7U) || filling > 2)
        return false;
    switch (static_cast<ManagedExecution>(mode)) {
    case ManagedExecution::instant:
    case ManagedExecution::request:
        return has_deviation;
    case ManagedExecution::market:
        return filling != 2 && !has_deviation && (mask & (1U << filling)) != 0;
    case ManagedExecution::exchange:
        return !has_deviation && (filling == 2 || (mask & (1U << filling)) != 0);
    default:
        return false;
    }
}

} // namespace mt5bridge::dispatch
