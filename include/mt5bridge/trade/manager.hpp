#pragma once

/// \file manager.hpp
/// \brief Move-only, host-thread C++17 facade for an optional V1 TradeManager session.

#include "manager_types.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

namespace mt5bridge {

class Client;

/// \brief Local API failure, never a broker verdict or permission to repeat a command.
class ManagerError : public std::runtime_error {
public:
    /// \brief Owns the diagnostic text and, if available, the worker's last published state.
    ManagerError(Mt5ManagerCall code, const char *message,
                 std::optional<Mt5ManagerSnapshotV1> last = std::nullopt)
        : std::runtime_error(message), code_(code), last_(last) {}

    /// \brief Machine-readable V1 call result.
    Mt5ManagerCall code() const { return code_; }
    /// \brief Historical only; may predate a side effect or a subsequent durable commit.
    const std::optional<Mt5ManagerSnapshotV1> &last_snapshot() const { return last_; }

private:
    Mt5ManagerCall code_;
    std::optional<Mt5ManagerSnapshotV1> last_;
};

/// \brief Pins an existing DEMO account and a stable, absolute UTF-8 journal directory.
struct TradeManagerOptions {
    std::string server;
    std::uint64_t login = 0;
    std::string directory;
    std::uint32_t event_capacity = 64;
};

/// \brief C++ owner of a DLL-managed asynchronous session. Calls belong to the Client owner thread.
/// \note A returned command id identifies local acceptance, not a broker result.
/// Destroy on the owner thread. Cross-thread destruction defers release to Client shutdown.
class TradeManager final {
public:
    /// \brief Called only from process_trade_events(), never by the DLL or a Python thread.
    using Handler = std::function<void(const Mt5ManagerEventV1 &)>;

    TradeManager(TradeManager &&) noexcept = default;
    /// \brief Ends the previous session even when replaced from its own callback.
    TradeManager &operator=(TradeManager &&other) noexcept {
        TradeManager incoming(std::move(other));
        state_.swap(incoming.state_);
        return *this;
    }
    TradeManager(const TradeManager &) = delete;
    TradeManager &operator=(const TradeManager &) = delete;

    /// \brief Detaches before the event pump can invoke a second handler.
    ~TradeManager() {
        if (state_ && state_->thread == std::this_thread::get_id() && state_->alive())
            state_->api.stop(std::exchange(state_->handle, 0));
    }

    /// \brief Submits operation 1 of a new trade. A different payload cannot reuse its key.
    std::uint64_t open(std::uint64_t trade_id, const std::string &symbol, TradeSide side,
                       std::uint64_t nanolots, DealPolicy policy) {
        if (symbol.find('\0') != std::string::npos)
            throw std::invalid_argument("invalid manager symbol");
        auto input = intent(MT5_MANAGER_OPEN, trade_id, 1, nanolots, policy);
        input.symbol_utf8 = symbol.c_str();
        input.side = static_cast<std::uint32_t>(side);
        return submit(input);
    }

    /// \brief Reduces only a verified remainder. The caller cannot supply a position ticket.
    std::uint64_t close(std::uint64_t trade_id, std::uint64_t operation_id,
                        std::uint64_t nanolots, DealPolicy policy) {
        return submit(intent(MT5_MANAGER_CLOSE, trade_id, operation_id, nanolots, policy));
    }

    /// \brief Cancels the preceding RETURN remainder, retaining any late deals.
    std::uint64_t cancel(std::uint64_t trade_id, std::uint64_t operation_id) {
        return submit(intent(MT5_MANAGER_CANCEL, trade_id, operation_id, 0, {}));
    }

    /// \brief Submits the caller's exact OPEN intent through the same V1 admission path.
    sdk::CommandId open(const sdk::OpenIntent &input) {
        return sdk::CommandId{open(static_cast<std::uint64_t>(input.trade_id), input.symbol,
                                   input.side, input.quantity.nanolots(), input.policy)};
    }

    /// \brief Submits a typed reduction; the manager still proves the target and side.
    sdk::CommandId close(const sdk::CloseIntent &input) {
        return sdk::CommandId{close(static_cast<std::uint64_t>(input.trade_id),
                                    static_cast<std::uint64_t>(input.operation_id),
                                    input.quantity.nanolots(), input.policy)};
    }

    /// \brief Removes only the verified preceding RETURN remainder, never the position.
    sdk::CommandId cancel_remainder(sdk::TradeId trade, sdk::OperationId operation) {
        return sdk::CommandId{cancel(static_cast<std::uint64_t>(trade),
                                    static_cast<std::uint64_t>(operation))};
    }

    /// \brief Rebuilds the session from durable records and broker observations. Never sends.
    std::uint64_t refresh() { return submit(intent(MT5_MANAGER_REFRESH, 0, 0, 0, {})); }

    /// \brief Returns the latest retained snapshot even after a GAP.
    Mt5ManagerSnapshotV1 snapshot() const {
        auto state = checked();
        Mt5ManagerSnapshotV1 out{};
        state->check(state->api.snapshot(state->handle, &out), &out);
        return out;
    }

    /// \brief Reads one V1 publication with distinct local command and retained trade fields.
    sdk::Snapshot snapshot_view() const { return sdk::Snapshot(snapshot()); }

    /// \brief Installs or clears the global event handler, including GAP notifications.
    void on_event(Handler handler) { checked()->global = std::move(handler); }

    /// \brief Installs a handler for a logical operation; pass an empty handler to remove it.
    void on_operation(std::uint64_t trade_id, std::uint64_t operation_id, Handler handler) {
        auto state = checked();
        const auto key = std::make_pair(trade_id, operation_id);
        if (handler)
            state->operations[key] = std::move(handler);
        else
            state->operations.erase(key);
    }

    /// \brief Pumps a bounded batch on this thread. Callbacks may query state or stop.
    /// \note No DLL, event-queue or interpreter lock is held during application code.
    std::size_t process_trade_events(std::size_t limit = 64) {
        const auto state = checked();
        if (state->pumping)
            throw std::logic_error("recursive manager event processing");
        state->pumping = true;
        std::size_t count = 0;
        try {
            while (count < limit && state->alive()) {
                Mt5ManagerEventV1 event{};
                state->check(state->api.poll(state->handle, &event));
                if (event.kind == MT5_MANAGER_EMPTY)
                    break;
                ++count;
                auto global = state->global;
                Handler local;
                if (event.kind == MT5_MANAGER_SNAPSHOT) {
                    const auto &s = event.snapshot;
                    const auto key = event.command_event && s.command_trade_id
                        ? std::make_pair(s.command_trade_id, s.command_operation_id)
                        : std::make_pair(s.trade_id, s.operation_id);
                    const auto found = state->operations.find(key);
                    if (found != state->operations.end())
                        local = found->second;
                }
                if (global)
                    global(event);
                if (local && state->alive())
                    local(event);
            }
        } catch (...) {
            state->pumping = false;
            throw;
        }
        state->pumping = false;
        return count;
    }

    /// \brief Idempotently ends this session. Runtime shutdown invalidates all sessions.
    void stop() {
        const auto state = state_;
        if (state && state->alive()) {
            state->owner_only();
            state->check(state->api.stop(state->handle));
            state->handle = 0;
        }
    }

private:
    friend class Client;

    /// \brief Shared locally during callback execution so even self-destruction is safe.
    struct State {
        Mt5ManagerApiV1 api{};
        Mt5ManagerHandle handle = 0;
        std::shared_ptr<const std::atomic<bool>> lifetime;
        std::thread::id thread;
        const char *(*error)() = nullptr;
        bool pumping = false;
        Handler global;
        std::map<std::pair<std::uint64_t, std::uint64_t>, Handler> operations;

        /// \brief Never call a function pointer after client shutdown or unload.
        bool alive() const { return handle && lifetime && lifetime->load(); }

        /// \brief Cross-thread calls cannot race Client shutdown and FreeLibrary.
        void owner_only() const {
            if (thread != std::this_thread::get_id())
                throw std::logic_error("manager requires the Client owner thread");
        }

        /// \brief Copy borrowed diagnostics before invoking the next bridge call.
        void check(int status, const Mt5ManagerSnapshotV1 *snapshot = nullptr) const {
            if (status == MT5_MANAGER_OK)
                return;
            const auto *message = error();
            throw ManagerError(static_cast<Mt5ManagerCall>(status),
                message && *message ? message : "manager operation failed",
                status == MT5_MANAGER_FAILURE && snapshot && snapshot->revision
                    ? std::optional<Mt5ManagerSnapshotV1>(*snapshot) : std::nullopt);
        }
    };

    TradeManager(Mt5ManagerApiV1 api, const TradeManagerOptions &options,
                 std::shared_ptr<const std::atomic<bool>> lifetime, const char *(*error)())
        : state_(std::make_shared<State>()) {
        if (options.server.find('\0') != std::string::npos ||
            options.directory.find('\0') != std::string::npos)
            throw std::invalid_argument("manager identity contains an embedded NUL");
        state_->api = api;
        state_->lifetime = std::move(lifetime);
        state_->thread = std::this_thread::get_id();
        state_->error = error;
        const Mt5ManagerOptionsV1 input{sizeof(Mt5ManagerOptionsV1), options.event_capacity,
            options.login, options.server.c_str(), options.directory.c_str()};
        state_->check(api.start(&input, &state_->handle));
    }

    /// \brief Validates thread and lifetime without dereferencing any unloaded code.
    std::shared_ptr<State> checked() const {
        auto state = state_;
        if (!state)
            throw std::logic_error("empty manager");
        state->owner_only();
        if (!state->alive())
            throw ManagerError(MT5_MANAGER_STOPPED, "manager stopped");
        return state;
    }

    /// \brief Zeroes every field unused by the selected action.
    static Mt5ManagerIntentV1 intent(std::uint32_t action, std::uint64_t trade,
                                      std::uint64_t operation, std::uint64_t nanolots,
                                      const DealPolicy &policy) {
        return {sizeof(Mt5ManagerIntentV1), action, trade, operation, nanolots, nullptr, 0,
                static_cast<std::uint32_t>(policy.filling), static_cast<std::uint32_t>(policy.execution),
                policy.deviation_points ? 1U : 0U, policy.deviation_points.value_or(0), 0};
    }

    /// \brief Returns only the local acknowledgement id.
    std::uint64_t submit(const Mt5ManagerIntentV1 &input) {
        const auto state = checked();
        std::uint64_t command = 0;
        state->check(state->api.submit(state->handle, &input, &command));
        return command;
    }

    std::shared_ptr<State> state_;
};

} // namespace mt5bridge
