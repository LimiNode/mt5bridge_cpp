/// \file managed_sdk_lifecycle_test.cpp
/// \brief Exercises the installed consumer with real callbacks and a deliberately slow fake.

#include <mt5bridge.hpp>

#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <thread>

namespace {
using namespace mt5bridge;
using namespace std::chrono_literals;

/// \brief Assertions remain active in optimized builds.
void require(bool ok, const char *why) {
    if (!ok)
        throw std::runtime_error(why);
}

/// \brief Bounds each observation in addition to the Python process timeout.
template<class Condition>
void until(Condition ready) {
    const auto deadline = std::chrono::steady_clock::now() + 15s;
    while (!ready()) {
        require(std::chrono::steady_clock::now() < deadline, "timed out waiting for manager");
        std::this_thread::sleep_for(5ms);
    }
}

/// \brief Checks that a stale or unsafe caller cannot proceed.
template<class Action>
void refuses(Action action) {
    try {
        action();
    } catch (const std::exception &) {
        return;
    }
    throw std::runtime_error("expected rejection");
}

/// \brief Installed C++17 surface: exact units, disjoint IDs, no inferred policy or status.
void sdk_contracts() {
    using namespace mt5bridge::sdk;
    require(LotQuantity::from_decimal("0.000000001").nanolots() == 1 &&
            LotQuantity::from_decimal("0.03").nanolots() == 30000000 &&
            LotQuantity::from_decimal("1").nanolots() == MT5BRIDGE_NANOLOTS_PER_LOT &&
            LotQuantity::from_decimal("0001.20").nanolots() == 1200000000 &&
            LotQuantity::from_decimal("18446744073.709551615").nanolots() == UINT64_MAX,
            "inexact decimal conversion");
    for (const auto text : {"", ".1", "3.", "1.2.3", "-1", "+0.1", " 1", "1 ", "1,5",
                            "1e2", "0", "0.0", "0.0000000001", "1.0000000000",
                            "18446744073.709551616", "18446744074", "9999999999999999999999"})
        refuses([&] { (void)LotQuantity::from_decimal(text); });
    refuses([] { (void)LotQuantity::from_nanolots(0); });
    refuses([] { (void)LotQuantity::from_nanolots(-1); });
    refuses([] { (void)DealPolicy::market(FillingPolicy::return_order); });
    refuses([] { (void)DealPolicy::exchange(static_cast<FillingPolicy>(0)); });
    const auto instant = DealPolicy::instant(FillingPolicy::fok, 0);
    const auto request = DealPolicy::request(FillingPolicy::ioc, 7);
    const auto exchange = DealPolicy::exchange(FillingPolicy::return_order);
    require(!DealPolicy::market(FillingPolicy::ioc).deviation_points &&
            instant.execution == ExecutionMode::instant && instant.deviation_points == 0 &&
            request.execution == ExecutionMode::request && request.deviation_points == 7 &&
            exchange.execution == ExecutionMode::exchange && !exchange.deviation_points &&
            exchange.filling == FillingPolicy::return_order, "typed policy drift");
    require(std::strcmp(status_name(MT5_MANAGER_RECONCILING), "RECONCILING") == 0 &&
            std::strcmp(status_name(UINT32_MAX), "UNKNOWN") == 0 &&
            std::strcmp(call_name(MT5_MANAGER_BUSY), "BUSY") == 0,
            "manager diagnostics must not imply a fill");
}

/// \brief Local status is machine-readable even when diagnostic text changes.
template<class Action>
void expect_error(Mt5ManagerCall code, Action action, const char *reason = "") {
    try {
        action();
    } catch (const ManagerError &error) {
        require(error.code() == code && std::strstr(error.what(), reason) && !error.last_snapshot(),
                "wrong manager failure code or diagnostic");
        return;
    }
    throw std::runtime_error("expected a manager failure");
}

/// \brief A complete OPEN under the same policy as the public example.
std::uint64_t open_one(TradeManager &manager, unsigned trade = 7) {
    return manager.open(trade, "EURUSD", TradeSide::buy, 30000000,
                        {ExecutionMode::market, FillingPolicy::ioc, {}});
}

/// \brief Waits for local completion without draining the bounded event stream.
void await(TradeManager &manager, std::uint64_t id) {
    until([&] {
        const auto snapshot = manager.snapshot();
        return snapshot.command_id == id && snapshot.command_complete;
    });
}

/// \brief Exercise real DLL shutdown, not just the loader's moved-from flags.
void replacement(Client &client, const wchar_t *path, const std::filesystem::path &root, bool fail) {
    Client incoming(path);
    if (fail) {
        refuses([&] { client = std::move(incoming); });
        require(std::filesystem::exists(root / "shutdown.called") && client.loaded() &&
                incoming.loaded(), "shutdown failure lost a handle");
        refuses([&] { incoming.initialize(); });
        return;
    }
    Client &alias = client;
    client = std::move(alias);
    require(client.loaded() && client.account_info().login == 424242, "self-move shut down runtime");
    client = std::move(incoming);
    require(client.loaded() && !incoming.loaded(), "initialized destination ignored replacement");
    refuses([&] { (void)client.account_info(); });
    refuses([&] { incoming.initialize(); });
    client.initialize();
    incoming.load(path);
    unsigned refused = 0;
    std::thread wrong_owner([&] {
        try {
            client = std::move(incoming);
        } catch (const std::runtime_error &) {
            ++refused;
        }
        try {
            incoming = std::move(client);
        } catch (const std::runtime_error &) {
            ++refused;
        }
    });
    wrong_owner.join();
    require(refused == 2 && incoming.loaded() && client.account_info().login == 424242,
            "wrong thread replaced runtime");
    incoming = std::move(client);
    require(!client.loaded() && incoming.account_info().login == 424242, "lost active source");
    client.load(path);
    refuses([&] { client.initialize(); });
    incoming.shutdown();
}

/// \brief Check durable evidence before and after the same typed intent is replayed.
void closed_market(TradeManager &manager, bool rejected, bool restart) {
    const auto check = [&] {
        const auto s = manager.snapshot();
        require(s.trade_id == 7 && s.operation_id == 1 && s.action == MT5_MANAGER_OPEN &&
                s.barrier_reached && !s.executed_nanolots && !s.open_nanolots && !s.position_ticket &&
                !s.position_identifier && !s.order_ticket && !s.deal_ticket,
                "market closed invented execution or ownership");
        if (rejected) {
            require(s.status == MT5_MANAGER_REJECTED && s.retcode == 10018 &&
                    s.trade_state == MT5_MANAGER_FLAT && !s.pending_nanolots &&
                    s.certainty == MT5_MANAGER_CONFIRMED && !s.needs_reconciliation,
                    "lost confirmed MARKET_CLOSED");
        } else {
            require(s.status == MT5_MANAGER_RECONCILING && s.certainty == MT5_MANAGER_UNCERTAIN &&
                    s.needs_reconciliation && !s.retcode, "untrustworthy rejection became certain");
        }
    };
    if (restart) {
        check();
        await(manager, manager.refresh());
        check();
    }
    const sdk::OpenIntent intent{sdk::TradeId{7}, "EURUSD", TradeSide::buy,
                                 sdk::LotQuantity::from_decimal("0.03"),
                                 DealPolicy::market(FillingPolicy::ioc)};
    const auto command = manager.open(intent);
    await(manager, static_cast<std::uint64_t>(command));
    check();
    const auto view = manager.snapshot_view();
    require(view.command.id == command && view.command.complete &&
            view.command.trade_id == intent.trade_id && view.trade.id == intent.trade_id &&
            view.trade.operation_id == sdk::OperationId{1} &&
            view.trade.needs_reconciliation != rejected &&
            view.trade.status == static_cast<std::uint32_t>(
                rejected ? MT5_MANAGER_REJECTED : MT5_MANAGER_RECONCILING),
            "command handling must not imply a fill");
    const auto s = manager.snapshot();
    require(s.command_trade_id == 7 && s.command_operation_id == 1 &&
            s.command_status == s.status, "duplicate command outcome lost");
}

/// \brief The order remains a receipt identity; only history can supply a deal.
void order_first(TradeManager &manager, bool filled, unsigned trade = 7) {
    const unsigned order = trade == 7 ? 7010 : 7020;
    const auto check = [&] {
        const auto s = manager.snapshot();
        require(s.trade_id == trade && s.operation_id == 1 && s.action == MT5_MANAGER_OPEN &&
                s.barrier_reached && s.order_ticket == order && s.retcode == 10008,
                "lost original order-only receipt");
        if (filled) {
            require(s.status == MT5_MANAGER_FILLED && s.certainty == MT5_MANAGER_CONFIRMED &&
                    !s.needs_reconciliation && s.trade_state == MT5_MANAGER_HOLDING &&
                    s.deal_ticket == order + 1 && s.position_identifier == order && s.position_ticket &&
                    s.open_nanolots == 30000000 && s.executed_nanolots == 30000000 &&
                    !s.pending_nanolots, "observed execution did not settle");
        } else {
            require(s.status == MT5_MANAGER_RECONCILING && s.certainty == MT5_MANAGER_UNCERTAIN &&
                    s.needs_reconciliation && s.trade_state == MT5_MANAGER_OPENING &&
                    !s.deal_ticket && !s.position_ticket && !s.position_identifier &&
                    !s.open_nanolots && !s.executed_nanolots && s.pending_nanolots == 30000000,
                    "order-only receipt was treated as execution");
        }
    };
    if (filled) {
        until([&] { return manager.snapshot().status == MT5_MANAGER_FILLED; });
        check();
    }
    await(manager, open_one(manager, trade));
    check();
}

/// \brief Startup observes the deal; refresh sees terminal history without that deal.
void vanished_deal(TradeManager &manager, unsigned retained) {
    const auto pending = [&] {
        const auto s = manager.snapshot();
        std::cout << "trade " << s.trade_id << " state=" << s.status << '/' << s.trade_state
                  << '/' << s.certainty << " observe=" << s.needs_reconciliation
                  << " pending=" << s.pending_nanolots << " executed=" << s.executed_nanolots
                  << " open=" << s.open_nanolots << " command=" << s.command_trade_id << ':'
                  << s.command_operation_id << '/' << s.command_status << '\n';
        require(s.status == MT5_MANAGER_RECONCILING && s.trade_state == MT5_MANAGER_OPENING &&
                s.certainty == MT5_MANAGER_UNCERTAIN && s.needs_reconciliation &&
                s.trade_id == retained && s.operation_id == 1 && s.action == MT5_MANAGER_OPEN &&
                s.barrier_reached && s.order_ticket == (retained == 7 ? 7010u : 7020u) && s.retcode == 10008 &&
                s.requested_nanolots == 30000000 && s.pending_nanolots == 30000000 &&
                !s.executed_nanolots && !s.open_nanolots && !s.position_ticket &&
                !s.position_identifier && !s.deal_ticket, "disappearing execution lost");
        return s;
    };
    pending();
    await(manager, manager.refresh());
    pending();
    await(manager, open_one(manager, retained));
    require(pending().command_status == MT5_MANAGER_RECONCILING, "duplicate was resolved");
    const auto blocked = [&](std::uint64_t id, unsigned action, unsigned trade, unsigned operation) {
        await(manager, id);
        const auto s = pending();
        require(s.command_complete && s.command_status == MT5_MANAGER_BLOCKED &&
                s.command_trade_id == trade && s.command_operation_id == operation &&
                s.command_action == action, "blocked command replaced the retained OPEN");
    };
    const DealPolicy policy{ExecutionMode::market, FillingPolicy::ioc, {}};
    blocked(manager.close(retained, 2, 10000000, policy), MT5_MANAGER_CLOSE, retained, 2);
    blocked(manager.cancel(retained, 2), MT5_MANAGER_CANCEL, retained, 2);
    blocked(manager.open(retained + 1, "EURUSD", TradeSide::buy, 10000000, policy),
            MT5_MANAGER_OPEN, retained + 1, 1);
}

/// \brief Remove a pre-read obstruction after startup. Do not send even a refresh.
void retry_marker(TradeManager &manager, const std::filesystem::path &root) {
    const auto waiting = manager.snapshot();
    require(waiting.status == MT5_MANAGER_RECONCILING && waiting.trade_id == 8 &&
            waiting.pending_nanolots == 30000000 && waiting.needs_reconciliation &&
            !std::filesystem::exists(root / "reads.jsonl"), "read past a failed marker");
    std::string name;
    std::ifstream(root / "obstruction") >> name;
    require(name.rfind("op-", 0) == 0 && std::filesystem::path(name).filename() == name &&
            std::filesystem::path(name).extension() == ".tmp" &&
            std::filesystem::is_directory(root / "journal" / name) &&
            std::filesystem::remove(root / "journal" / name), "missing test obstruction");
    until([&] { return manager.snapshot().status != MT5_MANAGER_RECONCILING; });
    const auto done = manager.snapshot();
    require(!done.command_id && done.revision > waiting.revision && done.trade_id == 8 &&
            done.status == MT5_MANAGER_CANCELLED && done.certainty == MT5_MANAGER_CONFIRMED &&
            done.order_ticket == 7020 && done.retcode == 10008 && done.barrier_reached &&
            !done.executed_nanolots && !done.open_nanolots && !done.pending_nanolots &&
            !done.needs_reconciliation, "worker did not resume observation");
}

/// \brief A later contradictory deal must supersede a retained FLAT projection.
void disputed_zero(TradeManager &manager) {
    const auto check = [&] {
        const auto s = manager.snapshot();
        require(s.status == MT5_MANAGER_CONFLICT && s.trade_state == MT5_MANAGER_UNRESOLVED &&
                s.certainty == MT5_MANAGER_UNCERTAIN && s.needs_reconciliation &&
                s.trade_id == 8 && s.operation_id == 1 && s.action == MT5_MANAGER_OPEN &&
                s.order_ticket == 7020 && s.retcode == 10008 && s.barrier_reached &&
                s.requested_nanolots == 30000000 && !s.pending_nanolots && !s.open_nanolots &&
                !s.executed_nanolots && !s.position_ticket && !s.position_identifier && !s.deal_ticket,
                "late execution lost or promoted to ownership");
    };
    check();
    await(manager, manager.refresh());
    check();
    await(manager, open_one(manager, 8));
    check();
    await(manager, manager.close(8, 2, 10000000, {ExecutionMode::market, FillingPolicy::ioc, {}}));
    check();
    await(manager, manager.cancel(8, 2));
    check();
    await(manager, open_one(manager, 9));
    check();
}

/// \brief The local command outcome must not borrow a different operation's broker status.
void command_outcomes(TradeManager &manager, const std::wstring &action) {
    const DealPolicy entry{ExecutionMode::exchange, FillingPolicy::return_order, {}};
    const DealPolicy exit{ExecutionMode::market, FillingPolicy::ioc, {}};
    if (action == L"after-close") {
        await(manager, manager.close(7, 4, 10000000, exit));
        const auto replay = [&](std::uint64_t id, std::uint64_t operation, std::uint32_t expected) {
            await(manager, id);
            const auto state = manager.snapshot();
            require(state.command_operation_id == operation && state.command_status == expected &&
                    state.operation_id == 4 && state.status == MT5_MANAGER_CLOSED &&
                    state.retcode == 10009 && !state.open_nanolots, "duplicate borrowed the last outcome");
        };
        replay(manager.open(7, "EURUSD", TradeSide::buy, 30000000, entry), 1, MT5_MANAGER_PARTIAL);
        const auto duplicate = manager.cancel_remainder(sdk::TradeId{7}, sdk::OperationId{2});
        replay(static_cast<std::uint64_t>(duplicate), 2, MT5_MANAGER_CANCELLED);
        replay(manager.close(7, 3, 10000000, exit), 3, MT5_MANAGER_REJECTED);
        return;
    }
    const bool removed = action == L"after-remove";
    if (removed) {
        await(manager, manager.open(7, "EURUSD", TradeSide::buy, 30000000, entry));
        const auto removal = manager.cancel_remainder(sdk::TradeId{7}, sdk::OperationId{2});
        await(manager, static_cast<std::uint64_t>(removal));
    } else {
        await(manager, manager.close(7, 3, 10000000, exit));
    }
    await(manager, manager.open(8, "EURUSD", TradeSide::buy, 10000000, removed ? entry : exit));
    const auto state = manager.snapshot();
    const auto view = sdk::Snapshot(state);
    require(view.command.trade_id == sdk::TradeId{8} && view.command.status == MT5_MANAGER_BLOCKED &&
            view.trade.id == sdk::TradeId{7} && view.trade.status == state.status &&
            view.trade.retcode == state.retcode, "retained state was overwritten by a refused intent");
    require(state.command_trade_id == 8 && state.command_operation_id == 1 &&
            state.command_status == MT5_MANAGER_BLOCKED && state.trade_id == 7 &&
            state.operation_id == (removed ? 2U : 3U) && state.open_nanolots == 10000000 &&
            state.retcode == (removed ? 10009U : 10006U) &&
            state.status == static_cast<std::uint32_t>(removed ? MT5_MANAGER_CANCELLED : MT5_MANAGER_REJECTED),
            "blocked OPEN inherited an earlier order outcome");
}

/// \brief A second symbol cannot create a second position or supersede the active trade.
void two_pairs(TradeManager &manager, bool restart) {
    const auto policy = DealPolicy::market(FillingPolicy::ioc);
    const auto next = [&] { return manager.open(8, "GBPUSD", TradeSide::sell, 30000000, policy); };
    if (!restart) {
        await(manager, open_one(manager));
        require(manager.snapshot().status == MT5_MANAGER_FILLED, "first OPEN did not fill");
        await(manager, next());
        const auto blocked = manager.snapshot();
        require(blocked.command_trade_id == 8 && blocked.command_status == MT5_MANAGER_BLOCKED &&
                blocked.trade_id == 7 && blocked.status == MT5_MANAGER_FILLED &&
                blocked.open_nanolots == 30000000, "second pair changed active trade");
        await(manager, manager.close(7, 2, 30000000, policy));
        require(manager.snapshot().status == MT5_MANAGER_CLOSED, "first pair did not close");
        await(manager, next());
    }
    const auto active = manager.snapshot();
    require(active.trade_id == 8 && active.status == MT5_MANAGER_FILLED && active.position_identifier,
            "second pair not owned after flat");
    await(manager, open_one(manager));
    require(manager.snapshot().command_status == MT5_MANAGER_BLOCKED, "stale key accepted");
    await(manager, next());
    const auto duplicate = manager.snapshot();
    require(duplicate.command_status == MT5_MANAGER_FILLED && duplicate.trade_id == 8 &&
            duplicate.position_identifier == active.position_identifier &&
            duplicate.open_nanolots == 30000000, "duplicate changed the retained position");
    if (restart) {
        await(manager, manager.close(8, 2, 30000000, policy));
        require(manager.snapshot().status == MT5_MANAGER_CLOSED, "second pair did not close");
    }
}

/// \brief Callback re-entry, GAP, thread ownership and DLL lifetime.
void events(Client &client, const TradeManagerOptions &options) {
    auto manager = client.start_trade_manager(options);
    expect_error(MT5_MANAGER_BUSY, [&] { (void)client.start_trade_manager(options); });
    expect_error(MT5_MANAGER_INVALID, [&] { (void)manager.cancel(7, 1); });
    auto foreign = options;
    foreign.directory += "-other";
    refuses([&] { (void)client.start_trade_manager(foreign); });
    bool blocked = false;
    std::thread other([&] {
        try {
            (void)manager.snapshot();
        } catch (const std::logic_error &) {
            blocked = true;
        }
    });
    other.join();
    require(blocked, "cross-thread owner access");
    const auto host = std::this_thread::get_id();
    require(manager.process_trade_events() == 1, "initial snapshot");
    unsigned gaps = 0;
    unsigned local = 0;
    unsigned snapshots = 0;
    manager.on_event([&](const auto &event) {
        require(std::this_thread::get_id() == host, "callback escaped host thread");
        require(client.account_info().login == options.login, "reentrant account query failed");
        require(manager.snapshot().open_nanolots == 30000000, "callback snapshot incorrect");
        refuses([&] { manager.process_trade_events(); });
        if (event.kind == MT5_MANAGER_GAP) {
            require(event.last_delivered_revision == 1, "incorrect GAP revision");
            ++gaps;
        } else {
            ++snapshots;
        }
    });
    manager.on_operation(7, 1, [&](const auto &event) {
        require(event.snapshot.revision == manager.snapshot().revision, "lost latest state");
        ++local;
    });
    await(manager, open_one(manager));
    await(manager, manager.refresh());
    require(manager.process_trade_events() == 2 && gaps == 1 && local == 1 && snapshots == 1,
            "expected one GAP followed by one authoritative snapshot");
    manager.on_event([&](const auto &) { manager.stop(); });
    await(manager, manager.refresh());
    require(manager.process_trade_events() == 1 && local == 1, "stop inside callback did not detach");
    manager.stop();
    expect_error(MT5_MANAGER_STOPPED, [&] { (void)manager.snapshot(); });
    std::optional<TradeManager> disposable(client.start_trade_manager(options));
    disposable->on_operation(7, 1, [&](const auto &) { ++local; });
    disposable->on_event([&](const auto &) { disposable.reset(); });
    require(disposable->process_trade_events() == 1 && !disposable && local == 1,
            "operation handler ran after manager destruction");
    auto restored = client.start_trade_manager(options);
    require(restored.snapshot().open_nanolots == 30000000, "same-process restart failed");
    restored.on_event([&](const auto &) { client.shutdown(); });
    require(restored.process_trade_events() == 1, "shutdown inside callback failed");
    client.unload();
    refuses([&] { (void)restored.refresh(); });
    restored.stop();
}

/// \brief Resolves the C path; Client::initialize itself short-circuits repeated calls.
template<class Function>
Function exported(const char *name) {
    const auto address = GetProcAddress(GetModuleHandleW(L"mt5_bridge.dll"), name);
    require(address != nullptr, "missing runtime export");
    Function result{};
    static_assert(sizeof(result) == sizeof(address));
    std::memcpy(&result, &address, sizeof(result));
    return result;
}

/// \brief The C stop contract includes joining an in-progress runtime shutdown.
void stop_race(Client &client, const TradeManagerOptions &options, const std::filesystem::path &root) {
    Mt5ManagerApiV1 api{};
    const auto get_api = exported<decltype(&mt5bridge_manager_api_v1)>("mt5bridge_manager_api_v1");
    require(get_api(sizeof(api), &api) == 0 && api.version == MT5BRIDGE_MANAGER_API_V1 &&
            api.struct_size == sizeof(api), "manager table missing");
    const Mt5ManagerOptionsV1 config{sizeof(config), 2, options.login,
                                     options.server.c_str(), options.directory.c_str()};
    Mt5ManagerHandle handle = 0;
    require(api.start(&config, &handle) == 0, "could not start C session");
    const Mt5ManagerIntentV1 intent{sizeof(intent), MT5_MANAGER_OPEN, 7, 1, 30000000, "EURUSD",
        MT5_MANAGER_BUY, MT5_MANAGER_IOC, MT5_MANAGER_MARKET, 0, 0, 0};
    std::uint64_t id = 0;
    require(api.submit(handle, &intent, &id) == 0 && id != 0, "C session refused valid OPEN");
    until([&] { return std::filesystem::exists(root / "calls.txt"); });
    bool joined = false;
    std::thread stopper([&] {
        Mt5ManagerSnapshotV1 snapshot{};
        while (api.snapshot(handle, &snapshot) == MT5_MANAGER_OK)
            std::this_thread::yield();
        joined = api.stop(handle) == 0 && std::filesystem::exists(root / "transport-returning");
    });
    client.shutdown();
    stopper.join();
    require(joined, "C stop returned before the transport during concurrent shutdown");
}

/// \brief Tests session shutdown while a transport call is active.
void stop_during_send(Client &client, const TradeManagerOptions &options,
                      const std::filesystem::path &root, const std::wstring &action) {
    std::optional<TradeManager> session(client.start_trade_manager(options));
    const auto id = open_one(*session);
    until([&] { return std::filesystem::exists(root / "calls.txt"); });
    const auto in_flight = session->snapshot();
    require(in_flight.status == MT5_MANAGER_DISPATCHING && in_flight.command_id == id &&
            in_flight.trade_id == 7 && in_flight.operation_id == 1 &&
            !in_flight.command_complete && in_flight.barrier_reached && !in_flight.retcode &&
            in_flight.trade_state == MT5_MANAGER_OPENING && !in_flight.open_nanolots &&
            in_flight.requested_nanolots == 30000000 && in_flight.needs_reconciliation,
            "durable barrier was invisible during transport");
    expect_error(MT5_MANAGER_BUSY, [&] { (void)session->refresh(); });
    expect_error(MT5_MANAGER_BUSY, [&] {
        (void)session->close({sdk::TradeId{7}, sdk::OperationId{2}, sdk::LotQuantity::from_decimal("0.01"),
                              DealPolicy::market(FillingPolicy::ioc)});
    });
    if (action == L"reinitialize") {
        const auto init = exported<decltype(&mt5bridge_initialize)>("mt5bridge_initialize");
        require(init(nullptr) == 0, "repeat initialize failed");
        std::ofstream(root / "initialized") << "1";
        require(!std::filesystem::exists(root / "init-timeout"), "repeat initialize waited for Python");
        await(*session, id);
    } else if (action == L"stop") {
        session->stop();
        session->stop();
    } else if (action == L"destroy") {
        session.reset();
    } else {
        client.shutdown();
        refuses([&] { (void)session->snapshot(); });
    }
}
} // namespace

/// \brief Each case uses a private fake image or deliberately contends for its lease.
int wmain(int argc, wchar_t **argv) try {
    require(argc == 4, "expected DLL, fake root and scenario");
    const std::wstring action(argv[3]);
    const std::filesystem::path root(argv[2]);
    Client client(argv[1]);
    client.initialize();
    std::string proof;
    std::ifstream(root / ("fake-session-" + std::to_string(GetCurrentProcessId()))) >> proof;
    require(proof == "test-only", "test module missing");
    const TradeManagerOptions options{"Manager-Demo", 424242, (root / "journal").u8string(), 2};
    if (action == L"replace" || action == L"shutdown-error") {
        sdk_contracts();
        replacement(client, argv[1], root, action == L"shutdown-error");
    } else if (action == L"rejected" || action == L"uncertain" ||
               action == L"restart-rejected" || action == L"restart-uncertain") {
        auto manager = client.start_trade_manager(options);
        closed_market(manager, action == L"rejected" || action == L"restart-rejected",
                      action.find(L"restart-") == 0);
    } else if (action == L"placed" || action == L"placed-next" || action == L"first-execution") {
        auto manager = client.start_trade_manager(options);
        order_first(manager, action == L"first-execution", action == L"placed-next" ? 8 : 7);
    } else if (action == L"vanished" || action == L"vanished-next") {
        auto manager = client.start_trade_manager(options);
        vanished_deal(manager, action == L"vanished-next" ? 8 : 7);
    } else if (action == L"retry-marker" || action == L"late-zero") {
        auto manager = client.start_trade_manager(options);
        if (action == L"retry-marker")
            retry_marker(manager, root);
        else
            disputed_zero(manager);
    } else if (action == L"events") {
        events(client, options);
    } else if (action == L"stop-race") {
        stop_race(client, options, root);
    } else if (action == L"stop" || action == L"destroy" || action == L"shutdown" ||
               action == L"reinitialize") {
        stop_during_send(client, options, root, action);
    } else if (action == L"worker-error") {
        auto manager = client.start_trade_manager(options);
        const auto id = open_one(manager);
        until([&] {
            try {
                (void)manager.snapshot();
                return false;
            } catch (const ManagerError &error) {
                const auto &last = error.last_snapshot();
                require(error.code() == MT5_MANAGER_FAILURE && last && last->command_id == id &&
                        last->status == MT5_MANAGER_DISPATCHING && last->barrier_reached &&
                        !last->command_complete && !last->retcode && !last->executed_nanolots &&
                        last->needs_reconciliation && std::strstr(error.what(), "after transport"),
                        "worker exception lost the last published barrier");
                return true;
            }
        });
        expect_error(MT5_MANAGER_FAILURE, [&] { manager.refresh(); }, "after transport");
        expect_error(MT5_MANAGER_FAILURE, [&] { manager.process_trade_events(); }, "after transport");
        manager.stop();
    } else if (action == L"refuse") {
        expect_error(MT5_MANAGER_UNAVAILABLE, [&] { (void)client.start_trade_manager(options); },
                     std::filesystem::exists(root / "held") ? "lease" : "pinned demo account");
    } else if (action == L"holder") {
        auto manager = client.start_trade_manager(options);
        std::ofstream(root / "held") << "1";
        until([&] { return std::filesystem::exists(root / "release"); });
        await(manager, open_one(manager));
        require(manager.snapshot().status == MT5_MANAGER_FILLED, "winning manager could not send");
    } else if (action == L"after-remove" || action == L"after-reject" || action == L"after-close") {
        auto manager = client.start_trade_manager(options);
        command_outcomes(manager, action);
    } else if (action == L"refused-remove" || action == L"uncertain-remove" || action == L"blocked-remove") {
        const bool refused = action == L"refused-remove";
        const bool blocked = action == L"blocked-remove";
        const std::uint32_t expected = blocked ? MT5_MANAGER_BLOCKED :
            refused ? MT5_MANAGER_REJECTED : MT5_MANAGER_RECONCILING;
        auto manager = client.start_trade_manager(options);
        const DealPolicy policy{ExecutionMode::exchange, FillingPolicy::return_order, {}};
        await(manager, manager.open(7, "EURUSD", TradeSide::buy, 30000000, policy));
        require(manager.snapshot().pending_nanolots == 20000000, "missing RETURN remainder");
        await(manager, manager.cancel(7, 2));
        const auto initial = manager.snapshot();
        require(initial.status == expected && initial.pending_nanolots == 20000000 &&
                initial.needs_reconciliation && initial.barrier_reached == (blocked ? 0U : 1U),
                "REMOVE hid the live RETURN order");
        for (const auto pending : {10000000u, 0u}) {
            std::ofstream(root / "fill.now") << "1";
            until([&] { return manager.snapshot().pending_nanolots == pending; });
            const auto state = manager.snapshot();
            require(state.open_nanolots == 30000000 - pending && state.operation_id == 2 &&
                    state.status == expected && state.barrier_reached == (blocked ? 0U : 1U) &&
                    state.retcode == (refused ? 10006U : 0U) &&
                    state.needs_reconciliation == ((!refused && !blocked) || pending ? 1U : 0U),
                    "REMOVE or late deal lost");
        }
    } else if (action == L"aged-return") {
        auto manager = client.start_trade_manager(options);
        require(manager.snapshot().pending_nanolots == 20000000, "missing recovered remainder");
        for (const auto pending : {10000000u, 0u}) {
            std::ofstream(root / "fill.now") << "1";
            until([&] { return manager.snapshot().pending_nanolots == pending; });
            const auto state = manager.snapshot();
            const std::uint32_t expected = pending ? MT5_MANAGER_PARTIAL : MT5_MANAGER_FILLED;
            require(state.status == expected &&
                    state.open_nanolots == 30000000 - pending &&
                    state.executed_nanolots == state.open_nanolots &&
                    state.order_ticket == 7010 && state.deal_ticket == 7011,
                    "aged RETURN lost identity or quantity");
        }
        await(manager, manager.refresh());
        require(manager.snapshot().open_nanolots == 30000000, "refresh lost late fills");
    } else if (action == L"two-pairs" || action == L"two-pairs-restart") {
        auto manager = client.start_trade_manager(options);
        two_pairs(manager, action == L"two-pairs-restart");
    } else if (action == L"late") {
        auto manager = client.start_trade_manager(options);
        if (!manager.snapshot().trade_id)
            await(manager, open_one(manager));
        require(manager.snapshot().needs_reconciliation && !manager.snapshot().executed_nanolots,
                "execution before observation");
        await(manager, manager.open(8, "EURUSD", TradeSide::buy, 10000000,
                                    {ExecutionMode::market, FillingPolicy::ioc, {}}));
        const auto blocked = manager.snapshot();
        require(blocked.trade_id == 7 && blocked.command_trade_id == 8 &&
                blocked.command_status == MT5_MANAGER_BLOCKED && blocked.command_action == MT5_MANAGER_OPEN &&
                blocked.needs_reconciliation && blocked.status == MT5_MANAGER_RECONCILING,
                "blocked second trade hid the pending first operation");
        manager.process_trade_events();
        unsigned late_events = 0;
        manager.on_operation(7, 1, [&](const auto &event) {
            require(!event.command_event && event.snapshot.status == MT5_MANAGER_FILLED,
                    "wrong event for delayed operation");
            ++late_events;
        });
        manager.on_operation(8, 1, [&](const auto &) {
            throw std::runtime_error("delayed fill routed to refused command");
        });
        std::ofstream(root / "history.ready") << "1";
        until([&] { return manager.snapshot().status == MT5_MANAGER_FILLED; });
        manager.process_trade_events();
        require(late_events == 1, "delayed fill missing from operation handler");
    } else if (action == L"late-start") {
        auto manager = client.start_trade_manager(options);
        await(manager, open_one(manager));
        require(manager.snapshot().needs_reconciliation, "late-start expected pending execution");
    } else {
        throw std::invalid_argument("unknown test");
    }
    client.shutdown();
    return 0;
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
