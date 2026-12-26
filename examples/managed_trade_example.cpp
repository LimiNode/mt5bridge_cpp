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
namespace sdk = mt5bridge::sdk;

/// \brief Waits for local completion; a timeout never causes another send.
sdk::Snapshot await(mt5bridge::TradeManager &manager, sdk::CommandId id) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    do {
        manager.process_trade_events();
        const auto snapshot = manager.snapshot_view();
        if (snapshot.command.id == id && snapshot.command.complete) {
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
            std::cout << "event " << s.revision << " status=" << sdk::status_name(s.status)
                      << " trade=" << s.trade_id << " operation=" << s.operation_id
                      << " order=" << s.order_ticket << " deal=" << s.deal_ticket
                      << " position=" << s.position_identifier << " ticket=" << s.position_ticket << '\n';
        }
    });
    const auto policy = mt5bridge::DealPolicy::market(mt5bridge::FillingPolicy::ioc);
    sdk::CommandId id{};
    if (action == L"open" || action == L"next")
        id = manager.open({action == L"open" ? sdk::TradeId{7} : sdk::TradeId{8},
                           "EURUSD", mt5bridge::TradeSide::buy,
                           sdk::LotQuantity::from_decimal(action == L"open" ? "0.03" : "0.01"), policy});
    else if (action == L"reduce")
        id = manager.close({sdk::TradeId{7}, sdk::OperationId{2},
                            sdk::LotQuantity::from_decimal("0.01"), policy});
    else if (action == L"finish")
        id = manager.close({sdk::TradeId{7}, sdk::OperationId{3},
                            sdk::LotQuantity::from_decimal("0.02"), policy});
    else if (action == L"recover")
        id = sdk::CommandId{manager.refresh()};
    else
        throw std::invalid_argument("unknown command");
    const auto snapshot = await(manager, id);
    const auto &trade = snapshot.trade;
    std::cout << "command handled: " << sdk::status_name(snapshot.command.status)
              << "; retained trade: " << sdk::status_name(trade.status)
              << "; needs observation: " << (trade.needs_reconciliation ? "yes" : "no") << '\n';
    std::cout << "result " << static_cast<std::uint64_t>(trade.id) << ' '
              << static_cast<std::uint64_t>(trade.operation_id) << ' '
              << trade.status << ' ' << trade.executed_nanolots << ' ' << trade.open_nanolots
              << ' ' << trade.pending_nanolots << ' ' << trade.retcode << '\n';
    manager.stop();
    client.shutdown();
    // Completion of this command alone does not establish broker execution.
    return trade.certainty == MT5_MANAGER_CONFIRMED && !trade.needs_reconciliation &&
           snapshot.command.status == trade.status &&
           (trade.status == MT5_MANAGER_FILLED || trade.status == MT5_MANAGER_CLOSED) ? 0 : 2;
} catch (const mt5bridge::ManagerError &error) {
    std::cerr << sdk::call_name(error.code()) << ": " << error.what() << '\n';
    return 1;
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
