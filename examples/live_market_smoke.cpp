/// \file live_market_smoke.cpp
/// \brief Runs a bounded native live check against an attached MetaTrader 5 terminal.

#include <chrono>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

#include <mt5bridge.hpp>

namespace {

/// \brief Bounded lookback used by the manual smoke for weekend-safe history.
constexpr auto kTickLookback = std::chrono::hours(72);
/// \brief Bounded M1 lookback that spans at least one completed session.
constexpr auto kRateLookback = std::chrono::hours(24 * 7);

/// \brief Prints a compact market-data diagnostic snapshot.
/// \param label Human-readable operation label.
/// \param diagnostics Snapshot returned by the bridge.
void print_diagnostics(const char *label, const Mt5FetchDiagnostics &diagnostics) {
    std::cout << label << " status=" << diagnostics.status
              << " complete=" << static_cast<unsigned>(diagnostics.complete)
              << " attempts=" << diagnostics.attempts
              << " retries=" << diagnostics.retries
              << " reconnects=" << diagnostics.reconnects
              << " warmup=" << static_cast<unsigned>(diagnostics.history_warmup_detected)
              << " last_error=" << diagnostics.last_mt5_error << '\n';
}

/// \brief Fails the smoke check when a range is not complete and non-empty.
/// \param label Human-readable operation label.
/// \param count Number of records returned by the operation.
/// \param diagnostics Snapshot returned by the bridge.
void require_complete(const char *label, std::size_t count,
                      const Mt5FetchDiagnostics &diagnostics) {
    if (count == 0 || diagnostics.status != MT5_FETCH_COMPLETE || !diagnostics.complete)
        throw std::runtime_error(std::string(label) +
                                 " did not return a complete non-empty range");
}

} // namespace

/// \brief Performs bounded terminal, tick-history, and bar-history checks.
/// \param argc Number of command-line arguments.
/// \param argv Optional symbol name (defaults to EURUSD).
/// \return Zero when all requested operations complete; non-zero on failure.
int main(int argc, char **argv) {
    const std::string symbol = argc > 1 ? argv[1] : "EURUSD";

    try {
        mt5bridge::Client bridge;
        bridge.load();
        bridge.initialize();

        std::cout << "terminal_metadata_available="
                  << !bridge.eval(R"({"method":"terminal_info"})").empty() << '\n';

        const auto now = std::chrono::system_clock::now();
        const auto now_msc = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 now.time_since_epoch())
                                 .count();

        Mt5FetchDiagnostics tick_diagnostics{};
        const auto ticks = bridge.copy_ticks_range(symbol, now_msc -
                                                       std::chrono::duration_cast<std::chrono::milliseconds>(
                                                           kTickLookback).count(), now_msc,
                                                   0, &tick_diagnostics);
        print_diagnostics("ticks", tick_diagnostics);
        std::cout << "ticks_count=" << ticks.size() << '\n';
        require_complete("ticks", ticks.size(), tick_diagnostics);

        const auto rate_period_msc = std::int64_t{60} * 1000;
        const auto rate_to_msc = (now_msc / rate_period_msc) * rate_period_msc;
        const auto rate_from_msc =
            ((rate_to_msc - std::chrono::duration_cast<std::chrono::milliseconds>(
                                  kRateLookback).count()) /
             rate_period_msc) *
            rate_period_msc;
        const auto rate_probe = bridge.query_rates_range(symbol, 1, rate_from_msc, rate_to_msc);
        print_diagnostics("rates_probe", rate_probe.diagnostics);
        if (rate_probe.values.empty())
            throw std::runtime_error("rates probe returned no available bars");

        // A weekend/holiday may leave the requested wall-clock endpoint
        // between sessions.  First discover the actual available bar span,
        // then apply the strict completeness contract to that observed span.
        std::int64_t actual_from_msc = rate_probe.values.front().time * 1000;
        std::int64_t actual_to_msc = actual_from_msc;
        for (const auto &rate : rate_probe.values) {
            const auto time_msc = rate.time * 1000;
            if (time_msc < actual_from_msc)
                actual_from_msc = time_msc;
            if (time_msc > actual_to_msc)
                actual_to_msc = time_msc;
        }
        Mt5FetchDiagnostics rate_diagnostics{};
        Mt5RateCoverageV1 rate_coverage{};
        const auto rates = bridge.copy_rates_range(symbol, 1, actual_from_msc, actual_to_msc,
                                                   &rate_diagnostics, &rate_coverage);
        print_diagnostics("rates", rate_diagnostics);
        std::cout << "rates_count=" << rates.size()
                  << " from_msc=" << actual_from_msc
                  << " to_msc=" << actual_to_msc << '\n';
        require_complete("rates", rates.size(), rate_diagnostics);

        // A nonempty historical window can be hours behind Market Watch.
        // The smoke is deliberately inconclusive on quiet sessions.
        auto subscription = bridge.subscribe_ticks(symbol);
        Mt5SubscriptionDiagnostics health{};
        bool received = false;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        do {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            bridge.process_events(32, [](const Mt5SubscriptionEvent *event, void *context) {
                if (event->type == MT5_SUBSCRIPTION_TICK_BATCH && event->count)
                    *static_cast<bool *>(context) = true;
                return 0;
            }, &received);
            if (!bridge.subscription_diagnostics(subscription.handle(), &health))
                throw std::runtime_error("subscription unavailable");
            if (health.history_lag_ms == MT5_HISTORY_CLOCK_UNCERTAIN)
                break;
            if (received && health.status == MT5_SUBSCRIPTION_READY && health.history_lag_ms >= 0)
                break;
        } while (std::chrono::steady_clock::now() < deadline);
        std::cout << "history_available=1 received=" << received
                  << " status=" << health.status << " history_lag_ms=" << health.history_lag_ms << '\n';
        subscription.reset();
        bridge.shutdown();
        if (!received || health.status != MT5_SUBSCRIPTION_READY || health.history_lag_ms < 0 ||
            health.history_lag_ms > 2000)
            throw std::runtime_error("current source head not proved; history only");
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "live smoke failed: " << error.what() << '\n';
        return 1;
    }
}
