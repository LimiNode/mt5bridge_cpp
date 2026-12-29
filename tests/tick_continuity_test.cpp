/// \file tick_continuity_test.cpp
/// \brief Exact overlap multiplicities, repair limits, restart and response fencing.

#include <mt5bridge/market/continuity.hpp>

namespace md = mt5bridge::market;

namespace {
/// \brief Release assertion for host-side verification.
void require(bool ok) {
    if (!ok)
        throw std::runtime_error("history continuity invariant failed");
}

/// \brief Deliver one ABI-compatible event for this fixture's only stream.
std::vector<md::StreamTick> input(md::TickContinuity &c, std::vector<Mt5Tick> ticks = {},
                                 int status = MT5_SUBSCRIPTION_READY, int gap = 0) {
    Mt5SubscriptionEvent e{};
    e.handle = {10, 5};
    e.type = gap ? MT5_SUBSCRIPTION_GAP :
             ticks.empty() ? MT5_SUBSCRIPTION_STATUS : MT5_SUBSCRIPTION_TICK_BATCH;
    e.status = status;
    e.ticks = ticks.data();
    e.count = ticks.size();
    e.gap_reason = gap;
    return c.accept(e);
}
} // namespace

/// \brief Deterministic host-side recovery contracts, independent of IPC timing.
int main() {
    using namespace mt5bridge::market;
    Mt5Tick a{}, b{}, c{}, d{};
    a.time_msc = 10;
    b.time_msc = 20;
    c.time_msc = 30;
    d.time_msc = 60;
    const Mt5SubscriptionHandle h{10, 5};
    const HistoryOptions options{HistoryMode::recover, 12, 100, 25, 4};
    TickContinuity raw(h, 0, {"PAIR", {}}, 0);
    require(input(raw, {a, a}).size() == 2 && !raw.continuous() && !raw.request());

    TickContinuity stream(h, 0, {"PAIR", {}}, 10, options);
    input(stream);
    require(!stream.continuous() && !stream.request());
    require(input(stream, {b, b}).empty());
    require(stream.complete(stream.request().value(), {a, a, b}, true).empty());
    require(stream.reason() == StreamReason::boundary_unproven);
    require(stream.complete(stream.request().value(), {a, a, b, b, b}, true).empty());
    require(stream.complete(stream.request().value(), {a, a, b, b}, false).empty());
    const auto warm = stream.complete(stream.request().value(), {a, a, b, b}, true);
    require(warm.size() == 4 && warm[0].origin == TickOrigin::history &&
            warm[3].origin == TickOrigin::overlap && stream.continuous());
    TickContinuity restart(h, 0, stream.checkpoint(), 0, options);
    input(restart);
    input(restart, {c});
    auto stale = restart.request().value();
    input(restart, {}, MT5_SUBSCRIPTION_RECONNECTING);
    bool rejected = false;
    try { restart.complete(stale, {b, b, c}, true); }
    catch (const std::invalid_argument &) { rejected = true; }
    require(rejected && !restart.continuous() && !restart.request());
    input(restart);
    require(!restart.request()); // Pre-disconnect anchor cannot cover a disconnect.
    input(restart, {c});
    auto current = restart.request().value();
    stale = current;
    ++stale.handle.generation;
    rejected = false;
    try { restart.complete(stale, {b, b, c}, true); }
    catch (const std::invalid_argument &) { rejected = true; }
    require(rejected && !restart.continuous());
    require(restart.complete(current, {b, c}, true).empty());
    const auto repaired = restart.complete(restart.request().value(), {b, b, b, c, c}, true);
    require(repaired.size() == 3 && repaired.front().tick.time_msc == 20);
    require(input(restart, {d}).empty() && restart.reason() == StreamReason::pause);
    require(restart.complete(restart.request().value(), {c, c, d}, true).size() == 1);
    input(restart, {}, 1, MT5_GAP_CONSUMER_OVERFLOW);
    require(!restart.request() && !restart.continuous());
    d.time_msc = 61;
    input(restart, {d});
    require(restart.request().has_value());
    input(restart, {}, 1, MT5_GAP_SOURCE_INCONSISTENCY);
    require(!restart.request() && restart.reason() == StreamReason::rewrite);

    TickContinuity busy(h, 0, {"PAIR", {}}, 10, options);
    input(busy);
    input(busy, {b});
    const auto active = busy.request().value();
    input(busy, {b, c, d});
    require(!busy.request());
    const auto extended = busy.complete(active, {a, b, b}, true);
    require(extended.size() == 4 && extended[2].origin == TickOrigin::overlap &&
            extended[3].origin == TickOrigin::live && busy.reason() == StreamReason::pause);
    require(busy.complete(busy.request().value(), {c, d}, true).size() == 1 && busy.continuous());

    input(busy, {}, 1, MT5_GAP_CONSUMER_OVERFLOW);
    input(busy, {d});
    auto e = d;
    ++e.time_msc;
    input(busy, {e});
    require(busy.complete(busy.request().value(), {d, e}, true).empty());
    const auto more = busy.complete(busy.request().value(), {d, d, e}, true);
    require(more.size() == 2 && more.front().tick.time_msc == d.time_msc);

    TickContinuity limited(h, 0, {"PAIR", {}}, 10, {HistoryMode::prefill, 2, 20, 0, 1});
    input(limited);
    input(limited, {b, b, c});
    require(!limited.request() && limited.reason() == StreamReason::overflow);
    TickContinuity long_gap(h, 0, {"PAIR", {}}, 10, {HistoryMode::recover, 8, 10});
    input(long_gap);
    input(long_gap, {c});
    require(!long_gap.request() && long_gap.reason() == StreamReason::window_limit);
    TickContinuity once(h, 0, {"PAIR", {}}, 10, {HistoryMode::prefill, 8, 10, 0, 1});
    input(once);
    input(once, {b});
    once.complete(once.request().value(), {b}, true);
    require(!once.request() && once.reason() == StreamReason::exhausted);
}
