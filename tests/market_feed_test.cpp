/// \file market_feed_test.cpp
/// \brief Installed SDK: one owner routes raw events and exposes bounded group state.

#include <mt5bridge/market.hpp>

#include <iostream>

using namespace std::chrono_literals;
namespace md = mt5bridge::market;

namespace {
/// \brief Keep integration assertions active in Release.
void require(bool ok, const char *why) {
    if (!ok)
        throw std::runtime_error(why);
}

/// \brief Negative control for the exclusive reader and generation guards.
template<class F>
void rejected(F f) {
    try { f(); } catch (const std::logic_error &) { return; }
    throw std::runtime_error("invalid market operation accepted");
}

/// \brief Wait on an observable predicate instead of assuming poll scheduling.
template<class Predicate>
void until(Predicate predicate) {
    const auto expires = std::chrono::steady_clock::now() + 5s;
    while (!predicate()) {
        require(std::chrono::steady_clock::now() < expires, "market observation deadline");
        std::this_thread::sleep_for(10ms);
    }
}

/// \brief One reader consumes the first GAP; the other defers both losses until repair.
void shared_rewrites(mt5bridge::Client &owner) {
    md::Feed feed(owner);
    auto fast = feed.watch({"SHARED"}, {25});
    auto slow = feed.watch({"SHARED"}, {25});
    const md::Quality quality{10000, 10000};
    std::size_t rows = 0, gaps = 0;
    const auto count = [&](const Mt5SubscriptionEvent &e) {
        rows += e.count;
        if (e.type == MT5_SUBSCRIPTION_GAP) {
            require(e.gap_reason == MT5_GAP_SOURCE_INCONSISTENCY && !e.dropped, "wrong gap");
            ++gaps;
        }
    };
    owner.symbol_capabilities("SEED");
    until([&] {
        feed.pump(16, count);
        return feed.latest(fast).ready(quality) && feed.latest(slow).ready(quality);
    });
    const auto t = feed.latest(fast).instruments[0].quote->tick.time_msc;
    require(rows == 4 && !gaps, "initial A,A per reader");
    owner.symbol_capabilities("TRIM"); // The fake first waits for the tail to pass T.
    until([&] { return feed.latest(fast).instruments[0].source.history_rewrites == 1; });
    for (const auto h : {fast, slow}) {
        const auto v = feed.latest(h);
        const auto &s = v.instruments[0].source;
        require(s.status == MT5_SUBSCRIPTION_READY && s.gap_reason == MT5_GAP_SOURCE_INCONSISTENCY &&
                !v.ready(quality), "queued loss must block a matched quote");
    }
    feed.pump(1, [&](const auto &e) {
        count(e);
        if (e.handle.id == slow.id)
            std::swap(fast, slow);
    });
    const auto first = feed.latest(fast).instruments[0];
    require(gaps == 1 && first.gap && first.gap->from_msc == t && first.gap->to_msc == t &&
            first.source.gap_reason == MT5_GAP_NONE && first.source.history_lag_ms >= 0 &&
            !feed.latest(slow).instruments[0].gap, "per-reader loss");

    owner.symbol_capabilities("RESTORE"); // A,A,B; wait for B without consuming it.
    until([&] { return feed.latest(fast).instruments[0].source.history_lag_ms == MT5_HISTORY_HEAD_UNVERIFIED; });
    owner.symbol_capabilities("HIDE");
    until([&] { return feed.latest(fast).instruments[0].source.history_rewrites == 2; });
    owner.symbol_capabilities("RESTORE");
    until([&] {
        feed.pump(16, count);
        return feed.latest(fast).instruments[0].source.history_lag_ms >= 0 &&
               feed.latest(slow).instruments[0].source.history_lag_ms >= 0;
    });
    const auto b = feed.latest(fast).instruments[0].quote->tick.time_msc;
    require(rows == 6 && gaps == 3 && b > t, "B once per reader; two GAPs plus one coalesced");
    rejected([&] { feed.acknowledge_repair(fast, 0, first.gap->revision); });
    const auto history = owner.copy_ticks_range("SHARED", t, b);
    require(history.size() == 3 && history[0].time_msc == t && history[1].time_msc == t &&
            history[2].time_msc == b, "repair history");
    for (const auto h : {fast, slow}) {
        const auto v = feed.latest(h);
        const auto &s = v.instruments[0];
        require(!v.ready(quality) && s.gap && s.gap->from_msc == t && s.gap->to_msc == b &&
                s.source.history_rewrites == 2 && s.source.gap_reason == MT5_GAP_NONE, "repair range");
        feed.acknowledge_repair(h, 0, s.gap->revision);
        require(feed.latest(h).ready(quality), "verified repair did not restore readiness");
    }
}
} // namespace

int wmain(int argc, wchar_t **argv) try {
    if (argc != 2)
        return 2;
    mt5bridge::Client owner(argv[1]);
    owner.initialize();
    shared_rewrites(owner);
    {
        auto raw = owner.subscribe_ticks("RAW");
        rejected([&] { md::Feed conflict(owner); });
    }
    md::Feed feed(owner);
    rejected([&] { md::Feed conflict(owner); });
    rejected([&] { owner.subscribe_ticks("RAW"); });
    rejected([&] { owner.process_events(1, nullptr, nullptr); });
    rejected([&] { owner.unsubscribe_all(); });
    const auto pair = feed.watch({"LIVE", "QUIET"}, {25, 16, 32, 64});
    auto stale = pair;
    ++stale.generation;
    rejected([&] { feed.latest(stale); });
    rejected([&] { feed.unwatch(stale); });
    bool wrong_thread = false;
    std::thread foreign([&] {
        try { feed.latest(pair); } catch (const std::logic_error &) { wrong_thread = true; }
    });
    foreign.join();
    require(wrong_thread, "foreign-thread snapshot");
    const auto peer = feed.watch({"LIVE", "AHEAD", "BAD"}, {25, 16, 32, 16});
    const auto tiny = feed.watch({"BURST"}, {25, 1, 2, 2});
    const auto thread = std::this_thread::get_id();
    bool first = false, second = false;
    until([&] {
        feed.pump(32, [&](const Mt5SubscriptionEvent &e) {
            require(thread == std::this_thread::get_id(), "callback thread");
            rejected([&] { feed.pump(); });
            if (e.type == MT5_SUBSCRIPTION_TICK_BATCH && !e.source_index) {
                first |= e.handle.id == pair.id;
                second |= e.handle.id == peer.id;
            }
        });
        return first && second && feed.latest(pair).ready({1000, 1000}) &&
               feed.latest(tiny).instruments[0].gap;
    });
    feed.refresh_account(peer);
    md::GroupSnapshot copy;
    until([&] {
        feed.pump();
        copy = feed.latest(peer);
        return copy.ready({1000, 1000, {0}});
    });
    require(!copy.ready({1000, 1000}) && copy.ready({1000, 1000, {0}}), "uncertain clock");
    require(copy.instruments[1].source.history_lag_ms == MT5_HISTORY_CLOCK_UNCERTAIN, "ahead");
    const auto &good = copy.instruments[0].permissions;
    require(good.value && good.value->trade_mode == 1 && good.value->trade_exemode == 2 &&
            (good.value->known_fields & MT5BRIDGE_SYMBOL_KNOWN_TRADE_EXEMODE) != 0, "permissions");
    require(!copy.instruments[2].permissions.value && !copy.instruments[2].permissions.error.empty(),
            "absent metadata");
    require(copy.positions.value && copy.positions.value->empty() && copy.orders.value &&
            copy.orders.value->empty(), "independent inventory");
    const auto overrun = feed.latest(tiny).instruments[0].gap.value();
    require(overrun.reason == MT5_GAP_CONSUMER_OVERFLOW && overrun.dropped_batches > 0,
            "overflow without drop evidence");
    feed.acknowledge_repair(tiny, 0, overrun.revision);
    rejected([&] { feed.acknowledge_repair(tiny, 0, overrun.revision); });
    const auto repaired = feed.latest(tiny);
    require(!repaired.instruments[0].gap && repaired.instruments[0].conflicting_prices &&
            !repaired.ready({5000, 1000}), "ambiguous tied prices");
    const auto anchor = feed.latest(pair).instruments[0].quote->tick.time_msc;
    until([&] {
        feed.pump();
        const auto group = feed.latest(pair);
        return group.ready({300, 300, {0}}) && !group.ready({300, 1000}) &&
               !group.ready({5000, 100}) && group.instruments[0].quote->tick.time_msc > anchor;
    });
    const auto back = feed.at_or_before(pair, anchor);
    require(!back.ready({5000, 5000}) && back.instruments[0].quote &&
            back.instruments[0].quote->tick.time_msc == anchor, "as-of selection");
    require(!feed.at_or_before(pair, 1).instruments[0].quote, "historical lookahead");
    feed.unwatch(tiny);
    rejected([&] { feed.latest(tiny); });

    bool propagated = false;
    until([&] {
        try {
            feed.pump(16, [](const auto &) { throw 7; });
        } catch (int value) {
            propagated = value == 7;
        }
        return propagated;
    });
    feed.unwatch(peer);
    bool stopped = false;
    until([&] {
        feed.pump(32, [&](const auto &event) {
            feed.unwatch(event.handle);
            owner.shutdown();
            stopped = true;
        });
        return stopped;
    });
    rejected([&] { feed.pump(); });
    std::cout << "market feed lifecycle OK\n";
    return 0;
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
