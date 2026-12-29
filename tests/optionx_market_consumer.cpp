/// \file optionx_market_consumer.cpp
/// \brief Optional external Router test: raw ABI stream + actual range reads, no bridge repair.

#include <optionx_cpp/market_data.hpp>
#include "../examples/fake_session.hpp"

#include <iostream>

namespace ox = optionx::market_data;

namespace {
/// \brief Project only the fields representable in the independent consumer.
optionx::Tick convert(const Mt5Tick &source) {
    optionx::Tick value{};
    value.time_ms = static_cast<uint64_t>(source.time_msc);
    value.bid = source.bid;
    value.ask = source.ask;
    value.last = source.last;
    value.volume = source.volume_real;
    return value;
}

/// \brief Translate requested windows only. The Router decides when to backfill.
struct Provider final : ox::BaseMarketDataProvider {
    mt5bridge::Client &client;
    uint64_t anchor;
    ox::MarketDataSubscriptionHandle active;
    unsigned reads = 0;

    /// \brief Use the test's last prefill tick as the provider clock.
    Provider(mt5bridge::Client &c, uint64_t now) : client(c), anchor(now) {}
    /// \brief Keep the prefill horizon deterministic even on a slow runner.
    uint64_t provider_time_ms() const noexcept override { return anchor; }

    /// \brief Bind the one raw subscription that is already pumping.
    bool subscribe_ticks(ox::TickSubscriptionRequest request, subscription_callback_t done) override {
        active = ox::MarketDataSubscriptionHandle::from_tick_request(provider_id(), 1, request);
        done(ox::MarketDataSubscriptionResult::subscribed(active));
        return true;
    }

    /// \brief The caller retains the underlying DLL handle.
    bool unsubscribe(ox::MarketDataSubscriptionHandle h, subscription_callback_t done) override {
        if (done)
            done(ox::MarketDataSubscriptionResult::unsubscribed(std::move(h)));
        return true;
    }

    /// \brief Translate timestamps without shifting or widening the requested range.
    bool fetch_tick_history(const optionx::TickHistoryRequest &r, tick_history_callback_t done) override {
        ++reads;
        Mt5FetchDiagnostics d{};
        auto ticks = client.copy_ticks_range("OPT", static_cast<int64_t>(r.from_time_ms),
            static_cast<int64_t>(r.to_time_ms), 0, &d);
        optionx::TickSequence history;
        history.symbol = "OPT";
        history.provider = "MT5";
        history.price_digits = 5;
        for (const auto &t : ticks)
            history.ticks.push_back(convert(t));
        done(optionx::TickHistoryResult::ok(std::move(history), d.complete != 0));
        return true;
    }

    /// \brief Simulate a gap after native delivery, not inside the DLL.
    void send(const Mt5Tick &source) {
        auto batch = std::make_unique<ox::TickDataBatch>();
        batch->subscription = active;
        batch->type = ox::MarketDataType::TICKS;
        batch->symbol = active.symbol;
        batch->price_digits = 5;
        auto tick = convert(source);
        optionx::mark_live_payload(tick.flags);
        batch->items.push_back(tick);
        on_tick_data()(std::move(batch));
    }
};

/// \brief Record the externally merged sequence and origin of the repaired tick.
struct Sink final : ox::IMarketDataSubscriber {
    std::vector<optionx::Tick> rows;
    /// \brief Own copies after the callback returns.
    void on_tick_data(const ox::TickDataBatch &batch) override {
        rows.insert(rows.end(), batch.items.begin(), batch.items.end());
    }
};
} // namespace

/// \brief Exercise a real external repair without enabling local recovery.
int wmain(int argc, wchar_t **argv) try {
    if (argc != 3)
        return 2;
    mt5bridge::Client client(argv[1]);
    example::start_fake(client, argv[2], "market-only");
    auto raw = client.subscribe_ticks("OPT", 0, 25);
    std::vector<Mt5Tick> rows;
    for (unsigned i = 0; i < 250 && rows.size() < 7; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        client.process_events(64, [](const Mt5SubscriptionEvent *e, void *p) {
            auto &out = *static_cast<std::vector<Mt5Tick> *>(p);
            if (e->type == MT5_SUBSCRIPTION_TICK_BATCH)
                out.insert(out.end(), e->ticks, e->ticks + e->count);
            return 0;
        }, &rows);
    }
    if (rows.size() < 7)
        throw std::runtime_error("raw feed not established");

    Provider provider(client, static_cast<uint64_t>(rows[3].time_msc));
    auto sink = std::make_shared<Sink>();
    ox::MarketDataRouter router;
    ox::TickSubscriptionRequest request("OPT");
    request.continuity.mode = ox::MarketDataContinuityMode::PREFILL_AND_RECOVER;
    request.continuity.prefill_lookback_ms = 80;
    request.continuity.expected_interval_ms = 40;
    request.continuity.max_backfill_ms = 1000;
    auto route = router.subscribe_ticks(provider, sink, request);
    provider.send(rows[4]);
    provider.send(rows[6]); // Intentionally skip rows[5].
    const auto snapshot = router.continuity_snapshot(route.router_id());
    std::cout << "raw=" << rows.size() << " history_reads=" << provider.reads
              << " external_rows=" << sink->rows.size() << '\n';
    if (!snapshot || snapshot->phase != ox::MarketDataContinuityPhase::LIVE ||
        provider.reads != 2 || sink->rows.size() != 6 ||
        !sink->rows.at(4).has_flag(optionx::MarketDataFlags::HISTORICAL))
        throw std::runtime_error("Router did not repair the missing item");
    for (std::size_t n = 0; n < sink->rows.size(); ++n)
        if (sink->rows[n].time_ms != static_cast<uint64_t>(rows[n + 1].time_msc) ||
            sink->rows[n].bid != rows[n + 1].bid)
            throw std::runtime_error("wrong repaired payload");
    raw.reset();
    client.shutdown();
    return 0;
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
