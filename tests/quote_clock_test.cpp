/// \file quote_clock_test.cpp
/// \brief Exercise freshness under independent monotonic and wall clocks.

#include "market/quote_clock.hpp"

#include <stdexcept>

namespace {
/// \brief Keep checks active under NDEBUG.
void require(bool condition) {
    if (!condition)
        throw std::runtime_error("incorrect clock verdict");
}
} // namespace

int main() {
    using namespace mt5bridge::market;
    constexpr ClockSample start{10000000, 50};
    QuoteClock clock(start);
    require(clock.lag(start) == MT5_HISTORY_NO_TICK);
    Mt5Tick tick{};
    tick.time_msc = start.utc_ms;
    clock.observe(&tick, tick, tick.time_msc, start);
    require(clock.lag(start) == 0);

    // Head arrived 1 ms past the read horizon, but before IPC completed.
    auto ipc = clock;
    auto next = tick;
    ++next.time_msc;
    constexpr ClockSample returned{start.utc_ms + 5, start.steady_ms + 5};
    ipc.observe(nullptr, next, next.time_msc, returned);
    require(ipc.lag(returned) == MT5_HISTORY_HEAD_UNVERIFIED);
    ipc.observe(&next, next, next.time_msc, returned);
    require(ipc.lag(returned) == 4);

    constexpr int64_t weekend = 2 * 24 * 60 * 60 * 1000;
    constexpr ClockSample monday{start.utc_ms + weekend, start.steady_ms + weekend};
    clock.observe(nullptr, tick, -1, monday);
    require(clock.lag(monday) == weekend);
    auto late = tick;
    --late.time_msc;
    clock.observe(&late, tick, late.time_msc, monday);
    require(clock.lag(monday) == weekend);

    auto current = tick;
    current.time_msc = monday.utc_ms;
    clock.observe(nullptr, current, tick.time_msc, monday);
    require(clock.lag(monday) == MT5_HISTORY_HEAD_UNVERIFIED);
    clock.observe(&current, current, current.time_msc, monday);
    require(clock.lag(monday) == 0);
    clock.observe(nullptr, {}, -1, monday);
    require(clock.lag(monday) == MT5_HISTORY_HEAD_UNVERIFIED);
    clock.observe(nullptr, current, current.time_msc, monday);
    require(clock.lag(monday) == 0);

    for (const int64_t step : {-7200000, 7200000}) {
        auto adjusted = clock;
        const ClockSample jumped{monday.utc_ms + step, monday.steady_ms};
        require(adjusted.lag(jumped) == MT5_HISTORY_CLOCK_UNCERTAIN);
        adjusted.observe(nullptr, current, current.time_msc, monday);
        require(adjusted.lag(monday) == MT5_HISTORY_CLOCK_UNCERTAIN && adjusted.uncertainty_epoch() == 1);
        auto polled = clock;
        polled.observe(nullptr, current, current.time_msc, jumped);
        require(polled.lag(monday) == MT5_HISTORY_CLOCK_UNCERTAIN);
    }
    clock.observe(nullptr, current, current.time_msc + 7200000, monday);
    require(clock.lag(monday) == MT5_HISTORY_CLOCK_UNCERTAIN);
    clock.observe(nullptr, current, current.time_msc + 7200000, monday);
    require(clock.uncertainty_epoch() == 1);
    clock.observe(nullptr, current, current.time_msc, monday);
    require(clock.lag(monday) == 0 && clock.uncertainty_epoch() == 1);
    clock.observe(nullptr, current, current.time_msc + 7200000, monday);
    require(clock.uncertainty_epoch() == 2);
}
