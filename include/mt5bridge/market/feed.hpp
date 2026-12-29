#pragma once

/// \file market/feed.hpp
/// \brief One owner-thread event pump for multiple non-atomic instrument groups.

#include <mt5bridge/client.hpp>

#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>
#include <deque>
#include <exception>
#include <functional>
#include <map>
#include <optional>
#include <utility>

namespace mt5bridge::market {

/// \brief Local times are monotonic, never interchangeable with a terminal timestamp.
using ReceiptTime = std::chrono::steady_clock::time_point;

/// \brief Independently sampled advisory data. No result means unavailable, not empty.
template<class T>
struct Observation {
    std::optional<T> value;
    ReceiptTime received{};
    std::string error;
};

/// \brief An unresolved loss blocks signals until the application reconciles this revision.
struct Gap {
    uint64_t revision = 0;
    Mt5GapReason reason = MT5_GAP_NONE;
    int64_t from_msc = -1;
    int64_t to_msc = -1;
    uint64_t dropped_batches = 0;
};

/// \brief Full raw tick and the time this application processed its batch.
struct Quote {
    Mt5Tick tick{};
    ReceiptTime received{};
};

/// \brief Source health is current even if the selected quote is historical.
struct Instrument {
    std::string symbol;
    std::optional<Quote> quote;
    bool conflicting_prices = false;
    Mt5SubscriptionDiagnostics source{};
    std::optional<Gap> gap;
    Observation<Mt5SymbolCapabilities> permissions;

    /// \brief Age since receipt. A late backfill cannot refresh a newer quote.
    int64_t delivery_age_ms(ReceiptTime now) const {
        return quote ? std::chrono::duration_cast<std::chrono::milliseconds>(
            now - quote->received).count() : -1;
    }
};

/// \brief All instruments are required unless a subset of indexes is supplied.
struct Quality {
    int64_t max_age_ms;
    int64_t max_skew_ms;
    std::vector<std::size_t> required{};
};

/// \brief Local revision of a latest-copy or bounded historical view, never a broker snapshot.
struct GroupSnapshot {
    Mt5SubscriptionHandle handle{};
    uint64_t revision = 0;
    std::vector<Instrument> instruments;
    Observation<std::vector<Mt5PositionSnapshot>> positions;
    Observation<std::vector<Mt5OrderSnapshot>> orders;
    std::optional<int64_t> cutoff_msc;
    bool drained = false;

    /// \brief Evaluate at decision time, not merely when this copy was created.
    /// \note A price-quality predicate only. Does not authorize a trade.
    bool ready(const Quality &quality) const {
        if (!drained || cutoff_msc || instruments.empty() ||
            quality.max_age_ms < 0 || quality.max_skew_ms < 0)
            return false;
        const auto now = std::chrono::steady_clock::now();
        const auto utc = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        int64_t first = INT64_MAX, last = 0;
        const auto usable = [&](std::size_t i) {
            if (i >= instruments.size())
                return false;
            const auto &s = instruments[i];
            const auto local = s.delivery_age_ms(now);
            if (!s.quote || s.gap || s.conflicting_prices || local < 0 ||
                local > quality.max_age_ms ||
                s.source.status != MT5_SUBSCRIPTION_READY || s.source.last_mt5_error != 0 ||
                s.source.history_lag_ms < 0 || s.source.history_lag_ms > quality.max_age_ms)
                return false;
            const auto &tick = s.quote->tick;
            if (!std::isfinite(tick.bid) || !std::isfinite(tick.ask) ||
                tick.bid <= 0 || tick.ask < tick.bid)
                return false;
            const auto t = tick.time_msc;
            if (t <= 0 || t > utc || utc - t > quality.max_age_ms)
                return false;
            first = (std::min)(first, t);
            last = (std::max)(last, t);
            return last - first <= quality.max_skew_ms;
        };
        if (!quality.required.empty())
            return std::all_of(quality.required.begin(), quality.required.end(), usable);
        for (std::size_t i = 0; i != instruments.size(); ++i)
            if (!usable(i))
                return false;
        return true;
    }
};

/// \brief Delivery settings for one group. The buffer is per symbol, in ticks.
struct FeedOptions {
    uint32_t interval_ms = 250;
    uint32_t max_batch = 1024;
    uint32_t capacity = 64;
    std::size_t history_ticks = 256;
};

/// \brief Exclusive C++ reader for an initialized Client. Use on its owner thread.
/// \note Do not mix with independent C ABI readers. Destroy on the owner thread,
/// outside callbacks. Unwatch and Client shutdown from a callback are supported.
class Feed {
    /// \brief One native subscription, its local copy, and bounded time-ordered tails.
    struct Group {
        Client::Subscription subscription;
        GroupSnapshot view;
        std::size_t capacity;
        std::vector<std::deque<Quote>> tails;
    };

    using Key = std::pair<uint64_t, uint64_t>;
    std::shared_ptr<Client::SubscriptionState> state_;
    std::map<Key, Group> groups_;
    bool drained_ = false;

    /// \brief Resolve moves of the owning Client, but never a replacement generation.
    Client &client() const {
        if (state_->owner_thread != std::this_thread::get_id() || !state_->alive)
            throw std::logic_error("wrong market owner or expired runtime");
        auto *owner = Client::active_client_.load();
        if (!owner || owner->subscription_state_ != state_)
            throw std::logic_error("market runtime replaced");
        return *owner;
    }

    /// \brief Unknown native handles are errors, never silently consumed.
    Group &find(Mt5SubscriptionHandle h) {
        const auto it = groups_.find({h.generation, h.id});
        if (it == groups_.end())
            throw std::logic_error("unowned market subscription");
        return it->second;
    }

    /// \brief Store by source time. Equal-time observations retain arrival order.
    static void append(std::deque<Quote> &tail, std::size_t limit, Quote quote) {
        auto after = std::upper_bound(tail.begin(), tail.end(), quote.tick.time_msc,
            [](int64_t t, const Quote &q) { return t < q.tick.time_msc; });
        tail.insert(after, quote);
        if (tail.size() > limit)
            tail.pop_front();
    }

    /// \brief Apply the event before invoking application code which may unsubscribe.
    void accept(const Mt5SubscriptionEvent &event) {
        auto &g = find(event.handle);
        auto &s = g.view.instruments.at(event.source_index);
        ++g.view.revision;
        if (event.type == MT5_SUBSCRIPTION_GAP) {
            const bool upstream = event.gap_reason == MT5_GAP_SOURCE_INCONSISTENCY;
            const auto from = upstream ? event.recovery_from_msc :
                (s.quote ? s.quote->tick.time_msc : -1);
            const auto to = upstream ? event.recovery_to_msc : -1;
            const auto old = s.gap;
            s.gap = Gap{g.view.revision, event.gap_reason,
                old ? (std::min)(from, old->from_msc) : from,
                old && (to < 0 || old->to_msc < 0) ? -1 : old ? (std::max)(to, old->to_msc) : to,
                (old ? old->dropped_batches : 0) + event.dropped};
        } else if (event.type == MT5_SUBSCRIPTION_TICK_BATCH) {
            auto &tail = g.tails[event.source_index];
            const auto received = std::chrono::steady_clock::now();
            for (std::size_t i = 0; i != event.count; ++i) {
                const auto &tick = event.ticks[i];
                if (tail.empty() || tick.time_msc > tail.back().tick.time_msc)
                    s.conflicting_prices = false;
                else if (tick.time_msc == tail.back().tick.time_msc &&
                         (tick.bid != tail.back().tick.bid || tick.ask != tail.back().tick.ask))
                    s.conflicting_prices = true;
                append(tail, g.capacity, Quote{tick, received});
            }
            if (!tail.empty())
                s.quote = tail.back();
        }
    }

    /// \brief Preserve individual sample times and errors; never turn a failed read into flat.
    template<class T, class Read>
    static void refresh(Observation<T> &sample, Read read) {
        try {
            sample.value = read();
            sample.received = std::chrono::steady_clock::now();
            sample.error.clear();
        } catch (const std::exception &error) {
            sample.error = error.what();
            sample.value.reset();
            sample.received = {};
        }
    }

public:
    /// \brief Called synchronously on the pump thread. Copy borrowed ticks before return.
    using Handler = std::function<void(const Mt5SubscriptionEvent &)>;

    /// \brief Claim the Client queue before registering the first group.
    explicit Feed(Client &owner) : state_(owner.subscription_state_) {
        owner.require_market_owner(nullptr);
        if (state_->pumping || !state_->handles.empty())
            throw std::logic_error("active low-level market reader");
        state_->feed = this;
    }
    Feed(const Feed &) = delete;
    Feed &operator=(const Feed &) = delete;

    /// \brief Release subscriptions before another reader can claim this generation.
    ~Feed() {
        groups_.clear();
        if (state_->owner_thread == std::this_thread::get_id())
            state_->feed = nullptr;
    }

    /// \brief Register a group. Input order defines persistent indexes until unwatch.
    Mt5SubscriptionHandle watch(const std::vector<std::string> &symbols, FeedOptions options = {}) {
        auto &owner = client();
        if (symbols.empty() || !options.history_ticks ||
            options.history_ticks > 1000000 / symbols.size())
            throw std::invalid_argument("empty or oversized market group");
        Group g{};
        g.tails.resize(symbols.size());
        g.capacity = options.history_ticks;
        std::vector<Mt5TickSourceRequest> sources;
        for (const auto &name : symbols) {
            if (name.empty() || name.find('\0') != std::string::npos)
                throw std::invalid_argument("invalid market symbol");
            sources.push_back({name.c_str(), 0, 0});
            g.view.instruments.emplace_back().symbol = name;
        }
        g.subscription = owner.subscribe_for({sources.data(), sources.size(),
            options.interval_ms, options.max_batch, options.capacity,
            MT5_DELIVERY_TICK_BATCH, 0, {0, 0}}, this);
        const auto h = g.view.handle = g.subscription.handle();
        groups_.emplace(Key{h.generation, h.id}, std::move(g));
        drained_ = false;
        return h;
    }

    /// \brief Cancel a group, including from its own callback. Reject stale generations.
    void unwatch(Mt5SubscriptionHandle h) {
        client();
        if (!groups_.erase({h.generation, h.id}))
            throw std::logic_error("unowned market subscription");
    }

    /// \brief Route bounded events by complete handle and index; rethrow user exceptions
    /// after the DLL returns. The triggering event has already been consumed.
    int pump(std::size_t limit = 128, const Handler &handler = {}) {
        if (limit == 0 || limit > static_cast<std::size_t>(INT_MAX))
            throw std::invalid_argument("market pump requires a positive bounded limit");
        struct Context {
            Feed &feed;
            const Handler &callback;
            std::exception_ptr error;
        } context{*this, handler, {}};
        drained_ = false;
        const int n = client().pump_for(limit, [](const Mt5SubscriptionEvent *event, void *raw) {
            auto &ctx = *static_cast<Context *>(raw);
            try {
                ctx.feed.accept(*event);
                if (ctx.callback)
                    ctx.callback(*event);
                return ctx.feed.state_->alive ? 0 : 1;
            } catch (...) {
                ctx.error = std::current_exception();
                return 1;
            }
        }, &context, this);
        if (context.error)
            std::rethrow_exception(context.error);
        drained_ = static_cast<std::size_t>(n) < limit;
        return n;
    }

    /// \brief Independent, explicit reads: no hidden broker calls in latest() or pump().
    void refresh_account(Mt5SubscriptionHandle h) {
        auto &owner = client();
        auto &view = find(h).view;
        for (auto &s : view.instruments)
            refresh(s.permissions, [&] { return owner.symbol_capabilities(s.symbol); });
        refresh(view.positions, [&] { return owner.positions(); });
        refresh(view.orders, [&] { return owner.orders(); });
        ++view.revision;
    }

    /// \brief Caller has reconciled the specified gap by range. A newer gap cannot be cleared.
    void acknowledge_repair(Mt5SubscriptionHandle h, std::size_t index, uint64_t revision) {
        client();
        auto &view = find(h).view;
        auto &gap = view.instruments.at(index).gap;
        if (!gap || gap->revision != revision)
            throw std::logic_error("wrong market gap revision");
        gap.reset();
        ++view.revision;
    }

    /// \brief Copy the group with current source diagnostics. No common broker instant.
    GroupSnapshot latest(Mt5SubscriptionHandle h) {
        auto &owner = client();
        auto &g = find(h);
        auto view = g.view;
        view.drained = drained_;
        for (uint32_t i = 0; i < view.instruments.size(); ++i)
            if (!owner.subscription_source_diagnostics(h, i, &view.instruments[i].source))
                throw std::runtime_error("market source no longer available");
        return view;
    }

    /// \brief For each instrument select its newest retained row at or before T (ms).
    /// A missing row stays empty. Account observations are not historical.
    GroupSnapshot at_or_before(Mt5SubscriptionHandle h, int64_t time_msc) {
        auto view = latest(h);
        view.cutoff_msc = time_msc;
        const auto &tails = find(h).tails;
        for (std::size_t i = 0; i < tails.size(); ++i) {
            auto &row = view.instruments[i].quote;
            row.reset();
            for (auto it = tails[i].rbegin(); it != tails[i].rend(); ++it)
                if (it->tick.time_msc <= time_msc) {
                    row = *it;
                    break;
                }
        }
        return view;
    }
};

} // namespace mt5bridge::market
