/// \file managed_worker.cpp
/// \brief Runs the session owner independently of the host event pump.

#include "managed_worker.hpp"

#include <chrono>
#include <limits>
#include <stdexcept>
#include <utility>
#if defined(MT5BRIDGE_INTERNAL_TESTING)
#include <windows.h>
#endif

namespace mt5bridge::trade {
namespace {

using Status = SessionStatus;

/// \brief Rejects unused fields too: a CANCEL must never carry an alternate ticket or side.
bool valid_intent(const Mt5ManagerIntentV1 &input) {
    if (input.struct_size != sizeof(input) || input.reserved)
        return false;
    const bool refresh = input.action == MT5_MANAGER_REFRESH;
    const bool open = input.action == MT5_MANAGER_OPEN;
    if (refresh || input.action == MT5_MANAGER_CANCEL) {
        const bool identity = refresh ? !input.trade_id && !input.operation_id :
                                        input.trade_id && input.operation_id > 1;
        return identity && !input.nanolots && !input.symbol_utf8 && !input.side && !input.filling &&
               !input.execution && !input.has_deviation && !input.deviation_points;
    }
    if (!input.trade_id || !input.nanolots || input.filling < MT5_MANAGER_FOK ||
        input.filling > MT5_MANAGER_RETURN || input.execution < MT5_MANAGER_MARKET ||
        input.execution > MT5_MANAGER_EXCHANGE)
        return false;
    const bool needs_points = input.execution == MT5_MANAGER_INSTANT || input.execution == MT5_MANAGER_REQUEST;
    if (input.has_deviation != (needs_points ? 1U : 0U) || (!needs_points && input.deviation_points) ||
        (input.execution == MT5_MANAGER_MARKET && input.filling == MT5_MANAGER_RETURN))
        return false;
    if (open)
        return input.operation_id == 1 && input.symbol_utf8 && *input.symbol_utf8 &&
               (input.side == MT5_MANAGER_BUY || input.side == MT5_MANAGER_SELL);
    return input.action == MT5_MANAGER_CLOSE && input.operation_id > 1 &&
           !input.side && !input.symbol_utf8;
}

/// \brief Maps the V1 constants only after validating their entire input domain.
dispatch::ManagedExecution execution(std::uint32_t mode) {
    using Mode = dispatch::ManagedExecution;
    switch (mode) {
    case MT5_MANAGER_INSTANT: return Mode::instant;
    case MT5_MANAGER_REQUEST: return Mode::request;
    case MT5_MANAGER_EXCHANGE: return Mode::exchange;
    case MT5_MANAGER_MARKET: return Mode::market;
    default: throw std::invalid_argument("unknown manager execution mode");
    }
}

/// \brief An unresolved broker result is not a request to repeat dispatch.
bool needs_observation(const SessionSnapshot &state) {
    return state.status == Status::reconciling ||
           ((state.status == Status::partial ||
             ((state.status == Status::blocked || state.status == Status::rejected) &&
              state.operation == OperationKind::cancel)) &&
            state.pending != 0);
}

/// \brief Copies only exact V1 quantities. Historical v1 whole lots are never silently rescaled.
Mt5ManagerSnapshotV1 describe(const SessionSnapshot &state) {
    Mt5ManagerSnapshotV1 out{};
    out.trade_id = state.trade_id;
    out.operation_id = state.operation_id;
    if (state.domain == dispatch::ManagedQuantityDomain::whole_lots &&
        (state.requested || state.open || state.executed || state.pending)) {
        out.status = MT5_MANAGER_CONFLICT;
        out.certainty = MT5_MANAGER_UNCERTAIN;
        out.trade_state = MT5_MANAGER_UNRESOLVED;
        out.needs_reconciliation = 1;
        return out;
    }
    out.action = state.operation == OperationKind::open ? MT5_MANAGER_OPEN :
                 state.operation == OperationKind::close ? MT5_MANAGER_CLOSE :
                 state.operation == OperationKind::cancel ? MT5_MANAGER_CANCEL : MT5_MANAGER_REFRESH;
    out.requested_nanolots = state.requested;
    out.executed_nanolots = state.executed;
    out.open_nanolots = state.open;
    out.pending_nanolots = state.pending;
    out.order_ticket = state.order_ticket;
    out.deal_ticket = state.deal_ticket;
    out.position_identifier = state.position_identifier;
    out.position_ticket = state.position_ticket;
    out.status = static_cast<std::uint32_t>(state.status);
    out.barrier_reached = state.barrier_reached;
    out.retcode = state.retcode;
    const bool conflict = state.status == Status::recovery_failed || state.status == Status::conflict ||
                          state.status == Status::unavailable;
    const bool confirmed = state.status == Status::filled || state.status == Status::partial ||
                           state.status == Status::cancelled || state.status == Status::rejected ||
                           state.status == Status::closed;
    const bool awaiting = state.status == Status::dispatching || needs_observation(state);
    out.needs_reconciliation = awaiting || conflict || state.pending != 0;
    out.certainty = confirmed ? MT5_MANAGER_CONFIRMED :
        out.needs_reconciliation ? MT5_MANAGER_UNCERTAIN : MT5_MANAGER_UNCONFIRMED;
    out.trade_state = conflict ? MT5_MANAGER_UNRESOLVED :
        state.status == Status::closed ||
        (state.operation == OperationKind::cancel && state.status == Status::rejected &&
         !state.open && !state.pending) ? MT5_MANAGER_COMPLETE :
        awaiting && !state.open && state.operation == OperationKind::open ? MT5_MANAGER_OPENING :
        awaiting && state.operation == OperationKind::close ? MT5_MANAGER_REDUCING :
        state.open ? MT5_MANAGER_HOLDING : MT5_MANAGER_FLAT;
    return out;
}

} // namespace

ManagedWorker::ManagedWorker(const Mt5ManagerOptionsV1 &options)
    : account_{options.server_utf8, options.login}, directory_(std::filesystem::u8path(options.directory_utf8)),
      capacity_(options.event_capacity) {
    if (!account_.valid() || account_.server.size() >= sizeof(Mt5AccountInfo{}.server) ||
        !directory_.is_absolute())
        throw std::invalid_argument("manager requires a bounded account and absolute journal directory");
}

ManagedWorker::~ManagedWorker() { stop(); }

void ManagedWorker::start() {
    thread_ = std::thread(&ManagedWorker::run, this);
}

bool ManagedWorker::ready() {
    std::unique_lock<std::mutex> lock(mutex_);
    changed_.wait(lock, [&] { return started_ || stopping_; });
    return started_ && !stopping_;
}

std::exception_ptr ManagedWorker::failure() {
    std::lock_guard<std::mutex> lock(mutex_);
    return failure_;
}

void ManagedWorker::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    changed_.notify_all();
    std::lock_guard<std::mutex> join(join_mutex_);
    if (thread_.joinable())
        thread_.join();
}

int ManagedWorker::submit(const Mt5ManagerIntentV1 &intent, std::uint64_t &id) {
    if (!valid_intent(intent))
        return MT5_MANAGER_INVALID;
    Command value{0, intent, intent.symbol_utf8 ? intent.symbol_utf8 : ""};
    value.intent.symbol_utf8 = nullptr;
    if (value.symbol.size() >= sizeof(Mt5SymbolCapabilities{}.symbol))
        return MT5_MANAGER_INVALID;
    std::lock_guard<std::mutex> lock(mutex_);
    if (failure_)
        return MT5_MANAGER_FAILURE;
    if (!started_ || stopping_)
        return MT5_MANAGER_STOPPED;
    if (busy_)
        return MT5_MANAGER_BUSY;
    if (next_id_ == (std::numeric_limits<std::uint64_t>::max)())
        return MT5_MANAGER_FAILURE;
    id = value.id = ++next_id_;
    command_ = std::move(value);
    busy_ = true;
    changed_.notify_one();
    return MT5_MANAGER_OK;
}

int ManagedWorker::snapshot(Mt5ManagerSnapshotV1 &out) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (failure_) {
        out = latest_;
        return MT5_MANAGER_FAILURE;
    }
    if (!started_ || stopping_)
        return MT5_MANAGER_STOPPED;
    out = latest_;
    return MT5_MANAGER_OK;
}

int ManagedWorker::poll(Mt5ManagerEventV1 &out) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (failure_)
        return MT5_MANAGER_FAILURE;
    if (!started_ || stopping_)
        return MT5_MANAGER_STOPPED;
    out = {};
    if (!events_.empty()) {
        out = events_.front();
        events_.pop_front();
        if (out.kind == MT5_MANAGER_SNAPSHOT)
            last_delivered_ = out.snapshot.revision;
    }
    return MT5_MANAGER_OK;
}

void ManagedWorker::publish(const SessionSnapshot &state, bool completed, const Command *command) {
    auto next = describe(state);
    std::lock_guard<std::mutex> lock(mutex_);
    next.command_id = command ? command->id : latest_.command_id;
    next.command_trade_id = command ? command->intent.trade_id : latest_.command_trade_id;
    next.command_operation_id = command ? command->intent.operation_id : latest_.command_operation_id;
    next.command_complete = completed;
    next.command_action = command ? command->intent.action : latest_.command_action;
    next.command_status = command ? static_cast<std::uint32_t>(command->status) : latest_.command_status;
    if (!command && started_ && next.status == latest_.status &&
        next.operation_id == latest_.operation_id && next.trade_id == latest_.trade_id &&
        next.executed_nanolots == latest_.executed_nanolots && next.open_nanolots == latest_.open_nanolots &&
        next.pending_nanolots == latest_.pending_nanolots && next.position_ticket == latest_.position_ticket &&
        next.order_ticket == latest_.order_ticket && next.deal_ticket == latest_.deal_ticket &&
        next.position_identifier == latest_.position_identifier && next.retcode == latest_.retcode)
        return;
    if (latest_.revision == (std::numeric_limits<std::uint64_t>::max)())
        throw std::overflow_error("manager revision exhausted");
    next.revision = latest_.revision + 1;
    latest_ = next;
    if (events_.size() == capacity_) {
        events_.clear();
        events_.push_back({MT5_MANAGER_GAP, 0, last_delivered_, {}});
    }
    events_.push_back({MT5_MANAGER_SNAPSHOT, command ? 1U : 0U, 0, latest_});
    started_ = true;
    if (command && completed)
        busy_ = false;
    changed_.notify_all();
}

SessionSnapshot ManagedWorker::run_command(ManagedSession &session, const Command &command) {
    const auto &intent = command.intent;
    if (intent.action == MT5_MANAGER_REFRESH)
        return session.recover();
    if (intent.action == MT5_MANAGER_CANCEL)
        return session.cancel(intent.trade_id, intent.operation_id);
    const auto mode = execution(intent.execution);
    const auto filling = static_cast<dispatch::ManagedOpenFilling>(intent.filling - 1);
    const auto deviation = intent.has_deviation ? std::optional<std::uint32_t>(intent.deviation_points)
                                                : std::nullopt;
    if (intent.action == MT5_MANAGER_CLOSE)
        return session.close(intent.trade_id, intent.operation_id, intent.nanolots, filling, mode, deviation);
    const auto side = intent.side == MT5_MANAGER_BUY ? dispatch::ManagedOpenSide::buy
                                                     : dispatch::ManagedOpenSide::sell;
    return session.open(intent.trade_id, {account_, command.symbol, side, intent.nanolots, filling,
                                          dispatch::ManagedQuantityDomain::nanolots, mode, deviation});
}

void ManagedWorker::run() try {
    Mt5AccountInfo selected{};
    if (mt5bridge_account_info(&selected) != 0 || make_account_key(selected) != account_ ||
        !(selected.known_fields & MT5BRIDGE_ACCOUNT_KNOWN_TRADE_MODE) || selected.trade_mode != 0)
        throw std::runtime_error("selected account must match the pinned demo account");
    std::optional<Command> command;
    ManagedSession session(directory_, account_);
    session.observe_dispatch([&](const SessionSnapshot &progress) {
        // The worker only queues POD data. No application callback can run here.
        auto &active = command.value();
        active.status = progress.status;
        publish(progress, false, &active);
    });
    auto state = session.recover();
    if (state.status == Status::unavailable)
        throw std::runtime_error("account lease unavailable");
    if (needs_observation(state))
        state = session.observe();
    publish(state, true);
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(mutex_);
            const auto wake = [&] { return command_.has_value() || stopping_; };
            if (needs_observation(state))
                changed_.wait_for(lock, std::chrono::milliseconds(500), wake);
            else
                changed_.wait(lock, wake);
            if (stopping_)
                return;
            command = std::move(command_);
            command_.reset();
        }
        if (command) {
            state = run_command(session, *command);
#if defined(MT5BRIDGE_INTERNAL_TESTING)
            if (state.barrier_reached &&
                GetEnvironmentVariableW(L"MT5BRIDGE_TEST_FAIL_AFTER_COMMAND", nullptr, 0))
                throw std::runtime_error("test worker failure after transport");
#endif
            command->status = state.replay_status.value_or(state.status);
            if (state.status == Status::blocked || state.status == Status::invalid_intent ||
                state.status == Status::conflict) {
                // Refusing a different intent must not stop observation of the durable one.
                state = session.recover();
            } else if (!state.replay_status && needs_observation(state)) {
                publish(state, false, &*command);
                state = session.observe();
                command->status = state.status;
            }
            publish(state, true, &*command);
        } else {
            // Periodic reconciliation has no command and no path to a send.
            state = session.observe();
            publish(state, true);
        }
    }
} catch (...) {
    std::lock_guard<std::mutex> lock(mutex_);
    failure_ = std::current_exception();
    stopping_ = true;
    changed_.notify_all();
}

} // namespace mt5bridge::trade
