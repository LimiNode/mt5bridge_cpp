/// \file managed_trade_example.cpp
/// \brief Runs one explicit fake-only command per process against an installed SDK.

#include <mt5bridge.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

namespace {

/// \brief Waits for local completion; a timeout never causes another send.
Mt5ManagerSnapshotV1 await(mt5bridge::TradeManager &manager, std::uint64_t id) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    do {
        manager.process_trade_events();
        const auto snapshot = manager.snapshot();
        if (snapshot.command_id == id && snapshot.command_complete) {
            manager.process_trade_events();
            return snapshot;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    } while (std::chrono::steady_clock::now() < deadline);
    throw std::runtime_error("observation timeout; recover the same session, do not resend");
}

/// \brief Accepts commands only with the process-local marker written by the test module.
void require_fake(const std::filesystem::path &root) {
    const auto marker = root / ("fake-session-" + std::to_string(GetCurrentProcessId()));
    std::string proof;
    if (!(std::ifstream(marker) >> proof) || proof != "test-only")
        throw std::runtime_error("this example requires tests/fake_manager_mt5_module");
}

} // namespace

/// \brief Arguments: DLL, absolute fake root, then open/reduce/recover/finish/next.
int wmain(int argc, wchar_t **argv) try {
    if (argc != 4)
        throw std::invalid_argument("expected DLL, fake root and command");
    const std::filesystem::path directory(argv[2]);
    const std::wstring action(argv[3]);
    mt5bridge::Client client(argv[1]);
    if (!client.has_trade_manager())
        throw std::runtime_error("TradeManager V1 not available");
    client.initialize();
    require_fake(directory);
    auto manager = client.start_trade_manager({"Manager-Demo", 424242, (directory / "journal").u8string()});
    manager.on_event([&](const Mt5ManagerEventV1 &event) {
        if (event.kind == MT5_MANAGER_GAP) {
            std::cout << "gap after " << event.last_delivered_revision
                      << ", current=" << manager.snapshot().revision << '\n';
        } else {
            const auto &s = event.snapshot;
            std::cout << "event " << s.revision << " status=" << s.status
                      << " trade=" << s.trade_id << " operation=" << s.operation_id
                      << " order=" << s.order_ticket << " deal=" << s.deal_ticket
                      << " position=" << s.position_identifier << " ticket=" << s.position_ticket << '\n';
        }
    });
    const mt5bridge::DealPolicy policy{mt5bridge::ExecutionMode::market, mt5bridge::FillingPolicy::ioc, {}};
    constexpr auto centilot = MT5BRIDGE_NANOLOTS_PER_LOT / 100;
    std::uint64_t id = 0;
    if (action == L"open" || action == L"next")
        id = manager.open(action == L"open" ? 7 : 8, "EURUSD", mt5bridge::TradeSide::buy,
                          action == L"open" ? 3 * centilot : centilot, policy);
    else if (action == L"reduce")
        id = manager.close(7, 2, centilot, policy);
    else if (action == L"finish")
        id = manager.close(7, 3, 2 * centilot, policy);
    else if (action == L"recover")
        id = manager.refresh();
    else
        throw std::invalid_argument("unknown command");
    const auto result = await(manager, id);
    std::cout << "result " << result.trade_id << ' ' << result.operation_id << ' '
              << result.status << ' ' << result.executed_nanolots << ' ' << result.open_nanolots
              << ' ' << result.pending_nanolots << ' ' << result.retcode << '\n';
    manager.stop();
    client.shutdown();
    return result.certainty == MT5_MANAGER_CONFIRMED && result.command_status == result.status &&
           (result.status == MT5_MANAGER_FILLED || result.status == MT5_MANAGER_CLOSED) ? 0 : 2;
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
