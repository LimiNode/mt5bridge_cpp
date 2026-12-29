/// \file sequential_bot.cpp
/// \brief Sequential, fake-only Market IOC example. Stop on any unconfirmed quantity.

#include "managed_example_wait.hpp"

#include <iostream>

namespace {
using namespace mt5bridge;
namespace sdk = mt5bridge::sdk;
using namespace std::chrono_literals;

/// \brief Do not confuse handling a command with owning the requested position.
void confirm(TradeManager &manager, sdk::CommandId command, sdk::TradeId id,
             sdk::OperationId operation, sdk::LotQuantity quantity, std::uint64_t remaining) {
    // Account replay grows with history. This bounds observation only, never
    // broker admission, quote freshness or the number of dispatches.
    const auto start = std::chrono::steady_clock::now();
    const auto s = example::await(manager, command, 600s);
    const auto waited = std::chrono::steady_clock::now() - start;
    const auto &t = s.trade;
    const std::uint32_t expected = remaining ? MT5_MANAGER_FILLED : MT5_MANAGER_CLOSED;
    // A blocked command can leave a different operation's receipt on screen.
    std::cout << "command=" << sdk::status_name(s.command.status)
              << " key=" << static_cast<std::uint64_t>(s.command.trade_id)
              << ':' << static_cast<std::uint64_t>(s.command.operation_id)
              << " wait_ms=" << std::chrono::duration_cast<std::chrono::milliseconds>(waited).count()
              << " retained=" << sdk::status_name(t.status)
              << " key=" << static_cast<std::uint64_t>(t.id)
              << ':' << static_cast<std::uint64_t>(t.operation_id)
              << " open=" << t.open_nanolots << " retained_retcode=" << t.retcode << std::endl;
    if (s.command.status != expected || t.status != expected ||
        s.command.trade_id != id || s.command.operation_id != operation ||
        t.id != id || t.operation_id != operation || t.needs_reconciliation ||
        t.certainty != MT5_MANAGER_CONFIRMED || t.pending_nanolots ||
        t.executed_nanolots != quantity.nanolots() || t.open_nanolots != remaining)
        throw std::runtime_error("stop; observe this journal, do not resend");
    std::this_thread::sleep_for(10ms);
}

/// \brief Alternate sides and pairs only after a confirmed flat account.
void cycle(TradeManager &manager, std::uint64_t number, bool partial) {
    const auto policy = DealPolicy::market(FillingPolicy::ioc);
    const sdk::TradeId id{number};
    const auto size = sdk::LotQuantity::from_decimal("0.03");
    const auto pair = number % 2 ? "EURUSD" : "GBPUSD";
    const auto side = number % 2 ? TradeSide::buy : TradeSide::sell;
    const auto accepted = manager.open({id, pair, side, size, policy});
    confirm(manager, accepted, id, sdk::OperationId{1}, size, size.nanolots());
    const auto reduce = [&](sdk::OperationId op, sdk::LotQuantity amount, std::uint64_t rest) {
        confirm(manager, manager.close({id, op, amount, policy}), id, op, amount, rest);
    };
    if (partial) {
        const auto rest = sdk::LotQuantity::from_decimal("0.02");
        reduce(sdk::OperationId{2}, sdk::LotQuantity::from_decimal("0.01"), rest.nanolots());
        reduce(sdk::OperationId{3}, rest, 0);
    } else {
        reduce(sdk::OperationId{2}, size, 0);
    }
}
} // namespace

/// \brief Arguments: installed DLL, absolute fake root, then partial, inspect or a run size.
int wmain(int argc, wchar_t **argv) try {
    if (argc != 4)
        throw std::invalid_argument("expected DLL, fake root and operation");
    const std::filesystem::path directory(argv[2]);
    const std::wstring action(argv[3]);
    mt5bridge::Client client(argv[1]);
    example::start_fake(client, directory, "test-only");
    const auto started = std::chrono::steady_clock::now();
    auto manager = client.start_trade_manager({"Manager-Demo", 424242, (directory / "journal").u8string()});
    const auto initial = manager.snapshot();
    const auto elapsed = std::chrono::steady_clock::now() - started;
    std::cout << "startup_us=" << std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count()
              << " trade=" << initial.trade_id << " operation=" << initial.operation_id
              << " status=" << mt5bridge::sdk::status_name(initial.status)
              << " open=" << initial.open_nanolots << " pending=" << initial.pending_nanolots << std::endl;
    if (action != L"inspect") {
        // A restart is observation-only. Never restart this loop from guessed keys.
        if (initial.status != MT5_MANAGER_IDLE || initial.trade_id)
            throw std::runtime_error("expected a fresh fake journal");
        const unsigned n = action == L"partial" || action == L"1" ? 1 :
                           action == L"10" ? 10 : action == L"100" ? 100 : 0;
        if (!n)
            throw std::invalid_argument("unknown example operation");
        for (unsigned i = 1; i <= n; ++i)
            cycle(manager, i, action == L"partial");
    }
    manager.stop();
    client.shutdown();
    return 0;
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
