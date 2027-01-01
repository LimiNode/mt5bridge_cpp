/// \file tick_continuity_test.cpp
/// \brief Exact overlap multiplicities, repair limits, restart and response fencing.

#include <mt5bridge/market/continuity.hpp>
#include <mt5bridge/market/feed.hpp>

#include <iostream>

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

/// \brief The terminal is shared: a range for a different symbol can reconnect it
/// while a slow pump still has a pre-disconnect tick in the ring.
void reconnect_between_pumps(mt5bridge::Client &owner) {
    using namespace std::chrono_literals;
    md::Feed feed(owner);
    const auto h = feed.watch({"SLOWPUMP"}, {20, 1});
    const auto until = std::chrono::steady_clock::now() + 8s;
    const auto wait = [&](auto predicate) {
        while (!predicate()) {
            require(std::chrono::steady_clock::now() < until);
            std::this_thread::sleep_for(10ms);
        }
    };
    std::optional<md::TickContinuity> stream;
    std::optional<Mt5SubscriptionEvent> status;
    wait([&] {
        feed.pump(16, [&](const auto &event) {
            if (event.type == MT5_SUBSCRIPTION_STATUS)
                status = event;
            if (event.type == MT5_SUBSCRIPTION_TICK_BATCH) {
                stream.emplace(h, 0, md::StreamCursor{"SLOWPUMP", {}}, event.ticks[0].time_msc,
                               md::HistoryOptions{md::HistoryMode::recover});
                stream->accept(status.value());
                stream->accept(event);
            }
        });
        return stream.has_value();
    });
    require(stream->repair(owner).size() == 1 && stream->continuous());
    const auto t = stream->checkpoint().boundary.front().time_msc;
    require(owner.copy_ticks_range("ADVANCE", t, t).size() == 1);
    wait([&] { return feed.latest(h).instruments[0].source.history_lag_ms == MT5_HISTORY_HEAD_UNVERIFIED; });
    Mt5FetchDiagnostics range{};
    require(owner.copy_ticks_range("RESET", t, t, 0, &range).size() == 1 && range.reconnects == 1);
    // A new subscriber can see the clean poll. The older member still owes
    // its application a reset; repair() may be called before the next pump.
    const auto late = feed.watch({"SLOWPUMP"}, {20, 1});
    wait([&] {
        return feed.latest(late).instruments[0].source.status == MT5_SUBSCRIPTION_READY;
    });
    feed.unwatch(late);
    const auto d = feed.latest(h).instruments[0].source;
    std::cout << "unacknowledged reset: status=" << d.status << " reconnects=" << d.reconnects << '\n';
    require(d.status == MT5_SUBSCRIPTION_RECONNECTING && d.reconnects == 1 && d.history_lag_ms < 0);
    int lost = 0, ready = 0, delivered = 0;
    wait([&] {
        feed.pump(1, [&](const auto &e) {
            const auto rows = stream->accept(e);
            if (e.type == MT5_SUBSCRIPTION_STATUS) {
                lost += e.status == MT5_SUBSCRIPTION_RECONNECTING;
                ready += e.status == MT5_SUBSCRIPTION_READY;
            } else if (e.type == MT5_SUBSCRIPTION_TICK_BATCH) {
                ++delivered;
                std::cout << "backlog=" << delivered << " disconnect=" << lost << " ready=" << ready
                          << " released=" << rows.size() << " continuous=" << stream->continuous() << '\n';
                require(rows.empty() && !stream->continuous());
                if (delivered == 1)
                    require(!stream->request());
            }
        });
        return delivered == 2;
    });
    require(lost == 1 && ready == 1);
    const auto repaired = stream->repair(owner);
    require(repaired.size() == 2 && repaired[0].tick.time_msc == t + 40 &&
            repaired[1].tick.time_msc == t + 80 && stream->continuous());
}

/// \brief A complete B..C comparison cannot repair an earlier removal of A.
/// Stop even when the pump has not delivered the native GAP yet.
void rewrite_before_history(mt5bridge::Client &owner) {
    using namespace std::chrono_literals;
    md::Feed feed(owner);
    const auto h = feed.watch({"REWRITE"}, {20});
    const auto until = std::chrono::steady_clock::now() + 6s;
    std::optional<md::TickContinuity> stream;
    std::optional<Mt5SubscriptionEvent> status;
    std::size_t delivered = 0;
    const auto pump_to = [&](std::size_t count) {
        while (delivered < count) {
            require(std::chrono::steady_clock::now() < until);
            feed.pump(16, [&](const auto &event) {
                if (event.type == MT5_SUBSCRIPTION_STATUS)
                    status = event;
                if (event.type == MT5_SUBSCRIPTION_TICK_BATCH) {
                    if (!stream) {
                        stream.emplace(h, 0, md::StreamCursor{"REWRITE", {}}, event.ticks[0].time_msc,
                                       md::HistoryOptions{md::HistoryMode::recover, 64, 5000, 30});
                        stream->accept(status.value());
                    }
                    delivered += event.count;
                }
                if (stream)
                    require(stream->accept(event).empty());
            });
            std::this_thread::sleep_for(5ms);
        }
    };
    pump_to(2);
    require(stream->repair(owner).size() == 2 && stream->continuous());
    const auto t = stream->checkpoint().boundary.front().time_msc;
    require(owner.copy_ticks_range("GROW", t, t).size() == 1);
    pump_to(3);
    require(stream->reason() == md::StreamReason::pause);
    // The overlap looks complete on the first page, then disappears on reread.
    require(stream->repair(owner).empty());
    Mt5FetchDiagnostics failed{};
    require(owner.last_fetch_diagnostics(&failed) && !failed.complete &&
            failed.status == MT5_FETCH_FATAL_ERROR);
    require(stream->reason() == md::StreamReason::history_failure && !stream->continuous() &&
            stream->checkpoint().boundary.size() == 1 && stream->checkpoint().boundary.front().time_msc == t);
    require(owner.copy_ticks_range("DROP", t, t).size() == 1);
    while (!feed.latest(h).instruments[0].source.history_rewrites) {
        require(std::chrono::steady_clock::now() < until);
        std::this_thread::sleep_for(5ms);
    }
    const auto late = feed.watch({"REWRITE"}, {20});
    const auto fresh = feed.latest(late).instruments[0].source;
    require(fresh.history_rewrites == 1 && fresh.gap_reason == MT5_GAP_NONE);
    feed.unwatch(late);
    require(feed.latest(h).instruments[0].source.gap_reason == MT5_GAP_SOURCE_INCONSISTENCY);
    const auto rows = stream->repair(owner);
    std::cout << "queued rewrite: released=" << rows.size()
              << " continuous=" << stream->continuous() << '\n';
    require(rows.empty() && stream->reason() == md::StreamReason::rewrite &&
            !stream->continuous() && stream->checkpoint().boundary.front().time_msc == t);
    feed.pump(16, [&](const auto &event) { require(stream->accept(event).empty()); });
    const auto after = feed.latest(h).instruments[0];
    require(after.gap && after.gap->reason == MT5_GAP_SOURCE_INCONSISTENCY &&
            after.gap->from_msc == t - 40 && after.source.gap_reason == MT5_GAP_NONE &&
            after.source.history_rewrites == 1 && !stream->continuous());
}

/// \brief A successful history retry cannot join two terminal connections.
void reconnect_during_history(mt5bridge::Client &owner, const char *symbol, bool success) {
    using namespace std::chrono_literals;
    md::Feed feed(owner);
    const auto h = feed.watch({symbol}, {25});
    std::optional<md::TickContinuity> stream;
    std::optional<Mt5SubscriptionEvent> status;
    const auto until = std::chrono::steady_clock::now() + 5s;
    const auto pump = [&] {
        require(std::chrono::steady_clock::now() < until);
        std::this_thread::sleep_for(10ms);
        feed.pump(16, [&](const Mt5SubscriptionEvent &event) {
            if (event.type == MT5_SUBSCRIPTION_STATUS)
                status = event;
            if (event.type == MT5_SUBSCRIPTION_TICK_BATCH && !stream) {
                stream.emplace(h, 0, md::StreamCursor{symbol, {}},
                               event.ticks[0].time_msc - 40, md::HistoryOptions{md::HistoryMode::recover});
                stream->accept(status.value());
            }
            if (stream)
                require(stream->accept(event).empty());
        });
    };
    while (!stream)
        pump();
    const auto rejected = stream->repair(owner);
    Mt5FetchDiagnostics d{};
    require(owner.last_fetch_diagnostics(&d) && bool(d.complete) == success && d.reconnects > 0);
    std::cout << "history: reconnects=" << d.reconnects << " complete=" << int(d.complete)
              << " published=" << rejected.size() << " continuous=" << stream->continuous() << '\n';
    require(rejected.empty() && stream->reason() == md::StreamReason::transport &&
            !stream->continuous() && !stream->request() && stream->checkpoint().boundary.empty());
    for (;;) {
        pump();
        const auto repaired = stream->repair(owner);
        if (repaired.empty()) {
            require(!stream->continuous());
            continue;
        }
        require(stream->continuous() && repaired.size() == 3 && repaired[0].origin == md::TickOrigin::history &&
                repaired[1].origin == md::TickOrigin::overlap &&
                repaired[2].origin == md::TickOrigin::overlap);
        break;
    }
    feed.unwatch(h);
}
} // namespace

/// \brief Verify actual IPC retry fencing and deterministic host-side recovery contracts.
int wmain(int argc, wchar_t **argv) try {
    if (argc != 2)
        return 2;
    mt5bridge::Client owner(argv[1]);
    owner.initialize();
    reconnect_during_history(owner, "REPAIR", true);
    reconnect_during_history(owner, "EXHAUST", false);
    reconnect_between_pumps(owner);
    rewrite_before_history(owner);
    owner.shutdown();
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
    return 0;
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
