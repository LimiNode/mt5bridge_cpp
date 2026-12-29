#pragma once

/// \file manager_types.hpp
/// \brief C++17 identities, exact lot input, execution policy and value views for manager V1.

#include "manager.h"

#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>

namespace mt5bridge {

/// \brief Explicit policy for a typed, isolated DEAL. Volumes are integer nanolots.
enum class TradeSide : std::uint32_t { buy = MT5_MANAGER_BUY, sell = MT5_MANAGER_SELL };
/// \brief Expected execution mode; the runtime checks the actual symbol.
enum class ExecutionMode : std::uint32_t {
    market = MT5_MANAGER_MARKET, instant = MT5_MANAGER_INSTANT,
    request = MT5_MANAGER_REQUEST, exchange = MT5_MANAGER_EXCHANGE
};
/// \brief No implicit filling default is selected by the broker adapter.
enum class FillingPolicy : std::uint32_t {
    fok = MT5_MANAGER_FOK, ioc = MT5_MANAGER_IOC, return_order = MT5_MANAGER_RETURN
};

/// \brief Non-Market prices are always supplied by the runtime, never the host.
struct DealPolicy {
    ExecutionMode execution{};
    FillingPolicy filling{};
    std::optional<std::uint32_t> deviation_points; ///< Required only for INSTANT and REQUEST.

    /// \brief Market orders have no host price or deviation and never allow RETURN.
    static DealPolicy market(FillingPolicy filling) {
        return make(ExecutionMode::market, filling, std::nullopt);
    }
    /// \brief Instant execution needs an explicit deviation in points, including zero.
    static DealPolicy instant(FillingPolicy filling, std::uint32_t points) {
        return make(ExecutionMode::instant, filling, points);
    }
    /// \brief Request execution needs an explicit deviation in points, including zero.
    static DealPolicy request(FillingPolicy filling, std::uint32_t points) {
        return make(ExecutionMode::request, filling, points);
    }
    /// \brief Exchange execution takes a runtime price and no deviation.
    static DealPolicy exchange(FillingPolicy filling) {
        return make(ExecutionMode::exchange, filling, std::nullopt);
    }

private:
    /// \brief Reject invalid combinations without replacing the worker's broker checks.
    static DealPolicy make(ExecutionMode execution, FillingPolicy filling,
                           std::optional<std::uint32_t> deviation) {
        if (filling != FillingPolicy::fok && filling != FillingPolicy::ioc &&
            (filling != FillingPolicy::return_order || execution == ExecutionMode::market))
            throw std::invalid_argument("invalid manager filling policy");
        return {execution, filling, deviation};
    }
};

namespace sdk {

/// \brief Durable trade identity. Operation 1 is always OPEN.
enum class TradeId : std::uint64_t {};
/// \brief Durable, consecutive identity within one trade.
enum class OperationId : std::uint64_t {};
/// \brief Session-local acknowledgement, not evidence of broker execution.
enum class CommandId : std::uint64_t {};

/// \brief Positive DEAL quantity. The broker grid is checked by the existing pipeline.
class LotQuantity final {
public:
    /// \brief Parses unsigned ASCII lots with at most nine fractional digits, without rounding.
    /// \throws std::invalid_argument for zero or malformed input; std::out_of_range on overflow.
    static LotQuantity from_decimal(std::string_view text) {
        if (text.empty() || text.front() == '.' || text.back() == '.')
            throw std::invalid_argument("expected a decimal lot quantity");
        std::uint64_t units = 0;
        const auto append = [&](unsigned digit) {
            if (units > ((std::numeric_limits<std::uint64_t>::max)() - digit) / 10)
                throw std::out_of_range("lot quantity exceeds uint64 nanolots");
            units = units * 10 + digit;
        };
        bool point = false;
        unsigned fraction = 0;
        for (const char c : text) {
            if (c == '.' && !point) {
                point = true;
                continue;
            }
            if (c < '0' || c > '9' || (point && ++fraction > 9))
                throw std::invalid_argument("expected unsigned lots with up to nine decimal places");
            append(static_cast<unsigned>(c - '0'));
        }
        for (; fraction < 9; ++fraction)
            append(0);
        return from_nanolots(units);
    }

    /// \brief Wraps exact input units, never inferring or rounding to a broker step.
    template<class Integer, std::enable_if_t<std::is_integral_v<Integer> &&
                                            !std::is_same_v<Integer, bool>, int> = 0>
    static LotQuantity from_nanolots(Integer units) {
        if (units <= 0)
            throw std::invalid_argument("lot quantity must be positive");
        return LotQuantity(static_cast<std::uint64_t>(units));
    }

    /// \brief Exact V1 quantity; one lot is one billion nanolots.
    constexpr std::uint64_t nanolots() const { return units_; }

private:
    explicit constexpr LotQuantity(std::uint64_t units) : units_(units) {}
    std::uint64_t units_;
};

/// \brief Inputs for OPEN; reusing the same key never requests another send.
struct OpenIntent {
    TradeId trade_id;
    std::string symbol;
    TradeSide side;
    LotQuantity quantity;
    DealPolicy policy;
};

/// \brief A reduction, not a second order side or a user-selected position.
struct CloseIntent {
    TradeId trade_id;
    OperationId operation_id;
    LotQuantity quantity;
    DealPolicy policy;
};

/// \brief The local command may name a different operation than the retained trade.
struct CommandSnapshot {
    CommandId id;
    TradeId trade_id;
    OperationId operation_id;
    std::uint32_t action;
    std::uint32_t status;
    bool complete; ///< The worker handled this command; not a fill or a broker acknowledgement.
};

/// \brief Last published trade evidence, including zero IDs for unknown tickets.
struct TradeSnapshot {
    TradeId id;
    OperationId operation_id;
    std::uint32_t action;
    std::uint32_t status;
    std::uint32_t state;
    std::uint32_t certainty;
    std::uint32_t retcode;
    bool barrier_reached;
    bool needs_reconciliation;
    std::uint64_t requested_nanolots;
    std::uint64_t executed_nanolots;
    std::uint64_t open_nanolots;
    std::uint64_t pending_nanolots;
    std::uint64_t order_ticket;
    std::uint64_t deal_ticket;
    std::uint64_t position_identifier;
    std::uint64_t position_ticket;
};

/// \brief One copied V1 publication; neither half references a manager or event buffer.
struct Snapshot {
    std::uint64_t revision;
    CommandSnapshot command;
    TradeSnapshot trade;

    /// \brief Project an event, current snapshot or explicitly historical diagnostic.
    explicit Snapshot(const Mt5ManagerSnapshotV1 &s)
        : revision(s.revision),
          command{CommandId{s.command_id}, TradeId{s.command_trade_id}, OperationId{s.command_operation_id},
                  s.command_action, s.command_status, s.command_complete != 0},
          trade{TradeId{s.trade_id}, OperationId{s.operation_id}, s.action, s.status,
                s.trade_state, s.certainty, s.retcode, s.barrier_reached != 0,
                s.needs_reconciliation != 0, s.requested_nanolots, s.executed_nanolots,
                s.open_nanolots, s.pending_nanolots, s.order_ticket, s.deal_ticket,
                s.position_identifier, s.position_ticket} {}
};

/// \brief Printable manager operation outcome, including an explicit future-value fallback.
inline const char *status_name(std::uint32_t status) {
    switch (status) {
    case MT5_MANAGER_OFFLINE: return "OFFLINE";
    case MT5_MANAGER_IDLE: return "IDLE";
    case MT5_MANAGER_PREPARED: return "PREPARED";
    case MT5_MANAGER_BLOCKED: return "BLOCKED";
    case MT5_MANAGER_INVALID_INTENT: return "INVALID_INTENT";
    case MT5_MANAGER_RECOVERY_FAILED: return "RECOVERY_FAILED";
    case MT5_MANAGER_REJECTED: return "REJECTED";
    case MT5_MANAGER_RECONCILING: return "RECONCILING";
    case MT5_MANAGER_PARTIAL: return "PARTIAL";
    case MT5_MANAGER_FILLED: return "FILLED";
    case MT5_MANAGER_CONFLICT: return "CONFLICT";
    case MT5_MANAGER_CLOSED: return "CLOSED";
    case MT5_MANAGER_CANCELLED: return "CANCELLED";
    case MT5_MANAGER_DISPATCHING: return "DISPATCHING";
    default: return "UNKNOWN";
    }
}

/// \brief Printable local call result, distinct from the broker retcode.
inline const char *call_name(Mt5ManagerCall code) {
    switch (code) {
    case MT5_MANAGER_OK: return "OK";
    case MT5_MANAGER_INVALID: return "INVALID";
    case MT5_MANAGER_STOPPED: return "STOPPED";
    case MT5_MANAGER_BUSY: return "BUSY";
    case MT5_MANAGER_UNAVAILABLE: return "UNAVAILABLE";
    case MT5_MANAGER_FAILURE: return "FAILURE";
    default: return "UNKNOWN";
    }
}

} // namespace sdk

} // namespace mt5bridge
