#pragma once

/// \file market/continuity.hpp
/// \brief Optional per-stream warm-up and bounded recovery above the raw event API.

#include <mt5bridge/client.hpp>

#include <algorithm>
#include <optional>
#include <unordered_map>
#include <utility>

namespace mt5bridge::market {

/// \brief Raw mode performs no range calls; prefill alone never retries a live gap.
enum class HistoryMode { raw, prefill, recover };
/// \brief A complete range is evidence for its interval only, never terminal readiness.
enum class StreamReason {
    none, awaiting_overlap, transport, gap, pause, overflow, history_failure,
    boundary_unproven, exhausted, window_limit, rewrite
};
/// \brief Live rows matched during repair carry both origins.
enum class TickOrigin { live, history, overlap };

/// \brief A single delivery with its actual provenance.
struct StreamTick {
    Mt5Tick tick;
    TickOrigin origin;
};

/// \brief Durable application cursor: persist all occurrences of the last millisecond.
struct StreamCursor {
    std::string symbol;
    std::vector<Mt5Tick> boundary;
};

/// \brief Ticket for a synchronous or externally scheduled range read.
struct RepairRequest {
    Mt5SubscriptionHandle handle;
    uint32_t index;
    uint64_t revision;
    int64_t from_msc;
    int64_t to_msc;
};

/// \brief The limits apply even to initial prefill. A pause is a probe, not proof of loss.
struct HistoryOptions {
    HistoryMode mode = HistoryMode::raw;
    std::size_t capacity = 4096;
    int64_t window_ms = 60000;
    int64_t probe_after_ms = 0;
    uint32_t attempts = 3;
};

/// \brief One optional downstream reconciler per symbol, not a second event pump.
/// \note Subscribe first, then route events here. Do not layer this on a recovering router.
class TickContinuity {
    StreamCursor cursor_;
    Mt5SubscriptionHandle handle_;
    uint32_t index_;
    HistoryOptions options_;
    int64_t start_;
    uint64_t revision_ = 0;
    uint32_t attempts_ = 0;
    StreamReason reason_;
    bool running_ = false;
    bool stopped_ = false;
    bool pending_ = false;
    bool need_anchor_ = true;
    bool restoring_ = false;
    int64_t pending_end_ = 0;
    std::vector<Mt5Tick> buffered_;

    /// \brief No implicit rebind to another runtime or stream.
    bool matches(Mt5SubscriptionHandle h, uint32_t i) const {
        return h.generation == handle_.generation && h.id == handle_.id && i == index_;
    }

    /// \brief Full ABI payload, including volume_real and flags.
    static std::string key(const Mt5Tick &tick) {
        return {reinterpret_cast<const char *>(&tick), sizeof(tick)};
    }

    /// \brief An unresolved rewrite or exhausted bound requires a new application bootstrap.
    void stop(StreamReason reason) {
        stopped_ = true;
        reason_ = reason;
        ++revision_;
    }

    /// \brief After a connection change only a new live anchor can resume recovery.
    void disconnect() {
        pending_ = false;
        need_anchor_ = true;
        if (options_.mode == HistoryMode::prefill)
            stop(StreamReason::transport);
        else
            reason_ = StreamReason::transport;
    }

    /// \brief Save the last bucket atomically with respect to the returned sequence.
    void advance(const std::vector<StreamTick> &rows) {
        if (rows.empty())
            return;
        const auto t = rows.back().tick.time_msc;
        std::vector<Mt5Tick> next;
        if (start_ == t)
            next = cursor_.boundary;
        for (const auto &row : rows)
            if (row.tick.time_msc == t)
                next.push_back(row.tick);
        if (next.size() > options_.capacity) {
            stop(StreamReason::overflow);
            return;
        }
        cursor_.boundary = std::move(next);
        start_ = t;
    }

public:
    /// \brief Bind to the full live identity and an exact inclusive prefill anchor (ms).
    /// A restored boundary overrides the initial anchor; raw mode never restores credit.
    TickContinuity(Mt5SubscriptionHandle h, uint32_t index, StreamCursor cursor,
                   int64_t start_ms, HistoryOptions options = {})
        : cursor_(std::move(cursor)), handle_(h), index_(index), options_(options),
          start_(start_ms), reason_(options.mode == HistoryMode::raw ?
              StreamReason::none : StreamReason::awaiting_overlap) {
        if (!h.id || !h.generation || cursor_.symbol.empty() ||
            cursor_.symbol.find('\0') != std::string::npos || start_ms < 0 ||
            !options.capacity || options.capacity > 1000000 || options.window_ms <= 0 ||
            options.probe_after_ms < 0 || !options.attempts ||
            cursor_.boundary.size() > options.capacity ||
            (options.mode == HistoryMode::raw && !cursor_.boundary.empty()))
            throw std::invalid_argument("invalid history options or cursor");
        if (!cursor_.boundary.empty()) {
            restoring_ = true;
            start_ = cursor_.boundary.front().time_msc;
            for (const auto &tick : cursor_.boundary)
                if (start_ < 0 || tick.time_msc != start_ || tick.reserved)
                    throw std::invalid_argument("invalid history boundary");
        }
    }

    /// \brief Reason to withhold continuity. Raw mode offers no continuity promise.
    StreamReason reason() const { return reason_; }
    /// \brief A complete overlap has been applied, not necessarily a current quote.
    bool continuous() const {
        return options_.mode != HistoryMode::raw && running_ && reason_ == StreamReason::none;
    }
    /// \brief Copy after successful downstream handling; persist alongside that state.
    StreamCursor checkpoint() const { return cursor_; }

    /// \brief Invoke from the group's event handler. Never calls back into Python.
    std::vector<StreamTick> accept(const Mt5SubscriptionEvent &e) {
        if (!matches(e.handle, e.source_index))
            throw std::invalid_argument("wrong market stream");
        if (stopped_)
            return {};
        const bool raw = options_.mode == HistoryMode::raw;
        if (e.type == MT5_SUBSCRIPTION_STATUS) {
            running_ = e.status == MT5_SUBSCRIPTION_READY;
            if (!running_ && (e.status != MT5_SUBSCRIPTION_STARTING || pending_))
                disconnect();
            return {};
        }
        if (e.type == MT5_SUBSCRIPTION_GAP) {
            pending_ = false;
            need_anchor_ = true;
            if (raw)
                reason_ = StreamReason::gap;
            else if (e.gap_reason == MT5_GAP_SOURCE_INCONSISTENCY)
                stop(StreamReason::rewrite);
            else if (options_.mode == HistoryMode::recover)
                reason_ = StreamReason::gap;
            else
                stop(StreamReason::gap);
            return {};
        }
        if (e.type != MT5_SUBSCRIPTION_TICK_BATCH || !e.count)
            return {};
        if (!e.ticks)
            throw std::invalid_argument("null market batch");
        if (raw) {
            std::vector<StreamTick> out;
            for (std::size_t i = 0; i != e.count; ++i)
                out.push_back({e.ticks[i], TickOrigin::live});
            return out;
        }
        if (e.count > options_.capacity - buffered_.size()) {
            stop(StreamReason::overflow);
            return {};
        }
        auto previous = buffered_.empty() ? start_ : buffered_.back().time_msc;
        for (std::size_t i = 0; i < e.count; ++i) {
            const auto &tick = e.ticks[i];
            if (tick.time_msc < previous || tick.reserved) {
                stop(StreamReason::rewrite);
                return {};
            }
            if (options_.mode == HistoryMode::recover && options_.probe_after_ms &&
                tick.time_msc - previous > options_.probe_after_ms && reason_ == StreamReason::none)
                reason_ = StreamReason::pause;
            previous = tick.time_msc;
        }
        if (!running_ && reason_ == StreamReason::none)
            reason_ = StreamReason::transport;
        if (reason_ != StreamReason::none) {
            if (running_)
                need_anchor_ = false;
            buffered_.insert(buffered_.end(), e.ticks, e.ticks + e.count);
            return {};
        }
        std::vector<StreamTick> out;
        for (std::size_t i = 0; i != e.count; ++i)
            out.push_back({e.ticks[i], TickOrigin::live});
        advance(out);
        return stopped_ ? std::vector<StreamTick>{} : out;
    }

    /// \brief Issue at most the configured number of requests. A live right anchor
    /// after the saved bucket is required; READY alone never generates a permit.
    std::optional<RepairRequest> request() {
        if (stopped_ || pending_ || !running_ || need_anchor_ || options_.mode == HistoryMode::raw ||
            reason_ == StreamReason::none || buffered_.empty())
            return {};
        const auto end = buffered_.back().time_msc;
        if (end - start_ > options_.window_ms) {
            stop(StreamReason::window_limit);
            return {};
        }
        if (!cursor_.boundary.empty() && end == start_)
            return {};
        if (attempts_ >= options_.attempts) {
            stop(StreamReason::exhausted);
            return {};
        }
        ++attempts_;
        pending_ = true;
        pending_end_ = end;
        return RepairRequest{handle_, index_, ++revision_, start_, end};
    }

    /// \brief Accept only the current read. Incomplete confirmation never releases live backlog.
    std::vector<StreamTick> complete(const RepairRequest &r, const std::vector<Mt5Tick> &history,
                                     bool range_complete) {
        if (stopped_ || !pending_ || buffered_.empty() ||
            !matches(r.handle, r.index) || r.revision != revision_ ||
            r.from_msc != start_ || r.to_msc != pending_end_)
            throw std::invalid_argument("stale repair response");
        ++revision_;
        pending_ = false;
        if (!range_complete) {
            reason_ = StreamReason::history_failure;
            return {};
        }
        if (history.size() > options_.capacity) {
            stop(StreamReason::overflow);
            return {};
        }
        reason_ = StreamReason::boundary_unproven;
        if (history.empty() || history.front().time_msc != start_ ||
            history.back().time_msc != r.to_msc)
            return {};

        /// \brief Occurrences in the saved bucket, uncommitted live data and inclusive history.
        struct Counts {
            std::size_t old = 0;
            std::size_t live = 0;
            std::size_t seen = 0;
        };
        std::unordered_map<std::string, Counts> counts;
        for (const auto &tick : cursor_.boundary)
            ++counts[key(tick)].old;
        for (const auto &tick : buffered_)
            if (tick.time_msc <= pending_end_)
                ++counts[key(tick)].live;

        std::vector<StreamTick> out;
        auto previous = start_;
        for (const auto &tick : history) {
            if (tick.time_msc < previous || tick.reserved)
                return {};
            previous = tick.time_msc;
            auto &c = counts[key(tick)];
            ++c.seen;
            // Do not publish a right-edge row that can still be queued
            // in the native live ring. A later pump can extend the anchor.
            if (tick.time_msc == r.to_msc && c.seen > c.live)
                return {};
            if (c.seen > c.old) {
                const auto n = restoring_ ? c.seen : c.seen - c.old;
                out.push_back({tick, n <= c.live ? TickOrigin::overlap : TickOrigin::history});
            }
        }
        for (const auto &entry : counts) {
            const auto &c = entry.second;
            // A new subscription can replay a saved bucket. In the same
            // subscription each further live occurrence is additional.
            if (c.seen < c.old || c.seen < c.live + (restoring_ ? 0 : c.old))
                return {};
        }
        // A range can finish after a later event pump. Keep the right bucket
        // in the proof above; pass through the strictly newer live suffix.
        auto tail = buffered_.begin();
        while (tail != buffered_.end() && tail->time_msc <= pending_end_)
            ++tail;
        for (; tail != buffered_.end(); ++tail) {
            if (options_.mode == HistoryMode::recover && options_.probe_after_ms &&
                tail->time_msc - previous > options_.probe_after_ms)
                break;
            out.push_back({*tail, TickOrigin::live});
            previous = tail->time_msc;
        }
        advance(out);
        if (stopped_)
            return {};
        restoring_ = false;
        attempts_ = 0;
        buffered_.erase(buffered_.begin(), tail);
        reason_ = buffered_.empty() ? StreamReason::none : StreamReason::pause;
        return out;
    }

    /// \brief Synchronous convenience for use after pumping. Abort oversized history
    /// inside the chunk callback. Never propagate application exceptions through C.
    std::vector<StreamTick> repair(Client &owner) {
        const auto read = request();
        if (!read)
            return {};
        const auto connected = [&](Mt5SubscriptionDiagnostics &source) {
            if (!owner.subscription_source_diagnostics(handle_, index_, &source))
                stop(StreamReason::transport);
            // A rewrite before the left boundary can already be queued when
            // both samples see the same counter. Only a new bootstrap can fix it.
            else if (source.gap_reason == MT5_GAP_SOURCE_INCONSISTENCY)
                stop(StreamReason::rewrite);
            else if (source.status != MT5_SUBSCRIPTION_READY || source.last_mt5_error)
                disconnect();
            else
                return true;
            return false;
        };
        Mt5SubscriptionDiagnostics before{};
        if (!connected(before))
            return {};
        /// \brief Transient callback context (synchronous; no borrowed tick survives the call).
        struct Buffer {
            std::vector<Mt5Tick> values;
            std::size_t limit;
            bool failed;
        } buffer{{}, options_.capacity, false};
        bool fetched = false;
        try {
            owner.copy_ticks_range({cursor_.symbol.c_str(), read->from_msc, read->to_msc, 0, 0},
                1024, [](const Mt5Tick *ticks, std::size_t n, void *raw) {
                    auto &b = *static_cast<Buffer *>(raw);
                    if (n <= b.limit - b.values.size()) {
                        try {
                            b.values.insert(b.values.end(), ticks, ticks + n);
                            return 0;
                        } catch (...) {}
                    }
                    b.failed = true;
                    return 1;
                }, &buffer);
            fetched = true;
        } catch (const std::runtime_error &) {
            if (buffer.failed) {
                stop(StreamReason::overflow);
                return {};
            }
            // Even a failed range can have reinitialized the terminal.
        }
        Mt5FetchDiagnostics diagnostics{};
        const bool reported = owner.last_fetch_diagnostics(&diagnostics);
        Mt5SubscriptionDiagnostics after{};
        if (!connected(after))
            return {};
        if (before.history_rewrites != after.history_rewrites) {
            stop(StreamReason::rewrite);
            return {};
        }
        // A successful retry may have crossed a terminal reconnect even
        // when the poller has not delivered a STATUS change to the pump.
        if (before.reconnects != after.reconnects || diagnostics.reconnects) {
            disconnect();
            return {};
        }
        return complete(*read, buffer.values, fetched && reported && diagnostics.complete &&
                        diagnostics.status == MT5_FETCH_COMPLETE);
    }
};

} // namespace mt5bridge::market
