/// \file subscriptions.cpp
/// \brief Physical market poller, source rings, logical cursors and callback delivery.

#include "subscriptions.hpp"
#include "python_market.hpp"
#include "python_tick_head.hpp"
#include "quote_clock.hpp"
#include "realtime_ledger.hpp"
#include "runtime/call_admission.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <limits>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {
using namespace mt5bridge::runtime;
using namespace mt5bridge::market;

/// \struct RealtimeBatch
/// \brief Immutable tick batch retained by a physical source ring.
struct RealtimeBatch {
    uint64_t sequence = 0;
    std::vector<Mt5Tick> ticks;
};
/// \struct RealtimeSource
/// \brief Shared polling state for one symbol and tick filter.
struct RealtimeSource {
    std::string symbol;
    uint32_t flags = 0;
    uint32_t interval_ms = 250;
    uint32_t max_batch = 1024;
    uint32_t capacity = 64;
    int64_t initial_from_msc = -1;
    std::chrono::steady_clock::time_point next_poll{};
    uint64_t next_sequence = 1;
    int64_t cursor_time_msc = -1;
    int64_t overlap_ms = 1000;
    mt5bridge::market::RealtimeLedger ledger;
    mt5bridge::market::QuoteClock clock;
    Mt5SubscriptionDiagnostics diagnostics{};
    uint32_t consecutive_failures = 0;
    std::chrono::steady_clock::time_point retry_at{};
    Mt5SubscriptionStatus status = MT5_SUBSCRIPTION_STARTING;
    std::deque<RealtimeBatch> ring;
    std::vector<Mt5Tick> cursor_boundary;
    uint64_t inconsistency_epoch = 0;
    int64_t recovery_from_msc = -1;
    int64_t recovery_to_msc = -1;

    /// \brief Compute age at the actual diagnostic read, including between polls.
    Mt5SubscriptionDiagnostics health() const {
        auto result = diagnostics;
        result.history_lag_ms = clock.lag();
        return result;
    }
};
/// \struct RealtimeMember
/// \brief Logical subscriber cursor over a shared source ring.
struct RealtimeMember {
    std::shared_ptr<RealtimeSource> source;
    uint64_t next_sequence = 1;
    Mt5SubscriptionStatus delivered_status = static_cast<Mt5SubscriptionStatus>(-1);
    uint32_t interval_ms = 250;
    uint32_t max_batch = 1024;
    uint32_t capacity = 64;
    uint64_t dropped_batches = 0;
    Mt5GapReason last_gap_reason = MT5_GAP_NONE;
    uint64_t delivered_inconsistency_epoch = 0;
};

/// \struct RealtimeSubscription
/// \brief Logical group containing one member per requested symbol source.
struct RealtimeSubscription {
    Mt5SubscriptionHandle handle{};
    std::vector<RealtimeMember> members;
    std::size_t member_cursor = 0;
};
std::unordered_map<std::string, std::shared_ptr<RealtimeSource>> g_realtime_sources;
std::unordered_map<uint64_t, RealtimeSubscription> g_realtime_subscriptions;
std::vector<uint64_t> g_subscription_order;
std::size_t g_rr_cursor = 0;
uint64_t g_next_subscription_id = 1;
std::thread g_poller;
std::condition_variable g_poller_cv;

/// \brief Hard per-epoch tick budget preventing unbounded realtime catch-up allocations.
constexpr std::size_t kRealtimeEpochTickLimit = 1000000;
/// \brief Combined batch and queue capacity per physical source.
constexpr std::size_t kRealtimeMaxRetainedTicks = 1000000;
/// \brief Lower bound for overlap reconciliation in milliseconds.
constexpr int64_t kRealtimeMinOverlapMs = 1000;
/// \brief Upper bound for adaptive overlap reconciliation in milliseconds.
constexpr int64_t kRealtimeMaxOverlapMs = 60000;

/// \struct RealtimePageRead
/// \brief Owns one bounded realtime page copied out of Python.
struct RealtimePageRead {
    std::vector<Mt5Tick> values;
    int error_code = 1;
    bool ok = false;
    bool partial = false;
    bool fatal = false;
    bool reconnected = false;
};

/// \brief Reads one realtime page under one short market-data admission.
/// \param symbol Symbol requested from MetaTrader.
/// \param from_msc Inclusive page anchor in Unix milliseconds.
/// \param count Maximum number of physical ticks to request.
/// \param flags Effective COPY_TICKS_* mask.
/// \return POD page result; Python objects never leave this function.
RealtimePageRead read_realtime_page(const std::string &symbol, int64_t from_msc, int count,
                                    uint32_t flags) {
    RealtimePageRead result;
    RuntimeCallAdmission call;
    if (!call) {
        result.error_code = 0;
        return result;
    }
    GilScope gil(true);
    PyRef mt5(PyImport_ImportModule("MetaTrader5"));
    if (!mt5) {
        PyErr_Clear();
        result.error_code = 0;
        result.fatal = true;
        return result;
    }
    PyRef from(make_datetime(from_msc));
    PyRef ticks(from ? PyObject_CallMethod(mt5.get(), "copy_ticks_from", "sOii",
                                           symbol.c_str(), from.get(), count,
                                           static_cast<int>(flags))
                     : nullptr);
    if (!ticks || ticks.get() == Py_None) {
        PyErr_Clear();
        result.error_code = mt5_last_error_code(mt5.get());
        result.partial = is_transient_read_error(result.error_code);
        if (is_ipc_error(result.error_code) && reinitialize_terminal(mt5.get()))
            result.reconnected = true;
        return result;
    }
    if (!copy_ticks_array(ticks.get(), &result.values)) {
        PyErr_Clear();
        result.error_code = 0;
        result.fatal = true;
        return result;
    }
    result.error_code = mt5_last_error_code(mt5.get());
    result.partial = is_partial_read_error(result.error_code);
    if (is_ipc_error(result.error_code) && reinitialize_terminal(mt5.get()))
        result.reconnected = true;
    result.ok = true;
    return result;
}

/// \brief One separate market-data admission, not a cursor or a substitute history row.
std::optional<Mt5Tick> read_tick_head(const std::string &symbol) {
    RuntimeCallAdmission call;
    if (!call)
        return {};
    GilScope gil(true);
    PyRef mt5(PyImport_ImportModule("MetaTrader5"));
    if (!mt5) {
        PyErr_Clear();
        return {};
    }
    return mt5bridge::market::python_tick_head(mt5.get(), symbol.c_str());
}

/// \brief One physical poller entry per symbol and effective COPY_TICKS filter.
std::string realtime_source_key(const char *symbol, uint32_t flags) {
    return std::string(symbol) + "\n" + std::to_string(flags);
}

/// \brief Polls all active physical realtime sources while the runtime is alive.
void realtime_poller() try {
    for (;;) {
        std::vector<std::shared_ptr<RealtimeSource>> sources;
        std::chrono::steady_clock::time_point wake_at{};
        {
            std::unique_lock<std::mutex> lock(g_mutex);
            if (g_runtime_state != RuntimeState::running)
                return;
            if (g_realtime_sources.empty()) {
                g_poller_cv.wait(lock, [] {
                    return g_runtime_state != RuntimeState::running ||
                           !g_realtime_sources.empty();
                });
                continue;
            }
            const auto now = std::chrono::steady_clock::now();
            wake_at = now + std::chrono::hours(24);
            for (const auto &entry : g_realtime_sources) {
                if (entry.second->status == MT5_SUBSCRIPTION_FAILED)
                    continue;
                sources.push_back(entry.second);
                auto due = entry.second->next_poll;
                if (entry.second->retry_at != std::chrono::steady_clock::time_point{})
                    due = std::max(due, entry.second->retry_at);
                wake_at = std::min(wake_at, due);
            }
            g_poller_cv.wait_until(lock, wake_at);
            if (g_runtime_state != RuntimeState::running)
                return;
        }

        // Snapshot each source under the state mutex, then perform the potentially slow
        // Python/IPC work without blocking unsubscribe, diagnostics, or process_events.
        for (const auto &source : sources) {
            const auto now = std::chrono::steady_clock::now();
            std::string symbol;
            uint32_t flags = 0, interval = 250, max_batch = 1024;
            int64_t cursor = -1, overlap_ms = 1000;
            std::vector<Mt5Tick> boundary_snapshot;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                if (g_runtime_state != RuntimeState::running || now < source->retry_at || now < source->next_poll)
                    continue;
                source->next_poll = now + std::chrono::milliseconds(source->interval_ms);
                symbol = source->symbol; flags = source->flags; interval = source->interval_ms;
                max_batch = source->max_batch;
                cursor = source->cursor_time_msc;
                boundary_snapshot = source->cursor_boundary;
                overlap_ms = source->overlap_ms;
            }

            std::vector<Mt5Tick> forward;
            std::vector<Mt5Tick> reconcile;
            int error_code = 1;
            int failure_code = 0;
            bool partial = false;
            bool upstream_partial = false;
            bool budget_exhausted = false;
            bool fatal = false;
            bool ok = true;
            bool reconnected = false;
            bool reconcile_complete = false;
            bool forward_complete = false;
            int64_t furthest_seen_ms = -1;
            std::vector<Mt5Tick> forward_boundary;
            const auto poll_started = std::chrono::steady_clock::now();
            const int64_t now_msc = static_cast<int64_t>(std::chrono::duration_cast<
                std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
            int64_t page_from = cursor >= 0 ? cursor :
                (source->initial_from_msc >= 0 ? source->initial_from_msc
                                               : std::max<int64_t>(0, now_msc - static_cast<int64_t>(interval) * 4));
            std::unordered_map<std::string, std::size_t> consumed_boundary;
            for (const auto &tick : boundary_snapshot)
                ++consumed_boundary[tick_payload_key(tick)];
            std::size_t consumed_boundary_count = boundary_snapshot.size();
            std::vector<Mt5Tick> boundary_records = boundary_snapshot;
            const uint32_t physical_page_size = std::max<uint32_t>(1024u, max_batch);
            for (uint32_t page_no = 0; page_no < 100000u; ++page_no) {
                const uint64_t requested = static_cast<uint64_t>(physical_page_size) +
                    consumed_boundary_count;
                const int count = static_cast<int>(std::min<uint64_t>(requested,
                    static_cast<uint64_t>(std::numeric_limits<int>::max())));
                RealtimePageRead read = read_realtime_page(symbol, page_from, count, flags);
                error_code = read.error_code;
                reconnected = reconnected || read.reconnected;
                if (read.fatal) {
                    ok = false;
                    fatal = true;
                    failure_code = 0;
                    break;
                }
                if (!read.ok) {
                    failure_code = error_code;
                    partial = read.partial;
                    upstream_partial = upstream_partial || partial;
                    ok = false;
                    break;
                }
                std::vector<Mt5Tick> page = std::move(read.values);
                if (error_code != 1 && is_transient_read_error(error_code)) {
                    failure_code = error_code;
                    upstream_partial = true;
                }
                if (read.partial)
                    partial = true;
                if (page.empty()) {
                    forward_complete = true;
                    break;
                }
                // copy_ticks_from() has no upper time bound. Rows newer than
                // this poll's snapshot must not advance the committed cursor.
                bool saw_after_snapshot = false;
                int64_t last_ts = page_from - 1;
                for (const auto &tick : page) {
                    furthest_seen_ms = std::max(furthest_seen_ms, tick.time_msc);
                    if (tick.time_msc > now_msc) {
                        saw_after_snapshot = true;
                        continue;
                    }
                    if (tick.time_msc >= page_from)
                        last_ts = std::max(last_ts, tick.time_msc);
                }
                // Keep the persistent boundary immutable while this page is
                // matched. Only the temporary copy is decremented; otherwise
                // repeated inclusive reads lose the original multiplicities.
                auto remaining_consumed = consumed_boundary;
                std::unordered_map<std::string, std::size_t> new_boundary;
                std::size_t new_boundary_count = 0;
                std::vector<Mt5Tick> new_boundary_records;
                for (const auto &tick : page) {
                    if (tick.time_msc < page_from || tick.time_msc > now_msc)
                        continue;
                    if (tick.time_msc == page_from) {
                        const auto key = tick_payload_key(tick);
                        auto it = remaining_consumed.find(key);
                        if (it != remaining_consumed.end() && it->second != 0) {
                            --it->second;
                            continue;
                        }
                        // Retain only the current timestamp as the next
                        // boundary. A late insert at the old timestamp is
                        // delivered but must not be mixed with a newer one.
                        if (last_ts == page_from) {
                            ++new_boundary[key];
                            ++new_boundary_count;
                            new_boundary_records.push_back(tick);
                        }
                    } else if (tick.time_msc == last_ts) {
                        ++new_boundary[tick_payload_key(tick)];
                        ++new_boundary_count;
                        new_boundary_records.push_back(tick);
                    }
                    forward.push_back(tick);
                    if (forward.size() >= kRealtimeEpochTickLimit) {
                        partial = true;
                        budget_exhausted = true;
                        break;
                    }
                }
                if (forward.size() >= kRealtimeEpochTickLimit)
                    break;
                if (last_ts < page_from) {
                    if (saw_after_snapshot)
                        forward_complete = true;
                    break;
                }
                if (last_ts == page_from && new_boundary_count == 0) {
                    // The inclusive boundary has been fully consumed; a full
                    // page with no new payload multiplicity is a successful
                    // end of traversal, not a partial recovery state.
                    forward_complete = true;
                    break;
                }
                const bool stayed_on_boundary = last_ts == page_from;
                if (stayed_on_boundary) {
                    consumed_boundary_count += new_boundary_count;
                    for (const auto &entry : new_boundary)
                        consumed_boundary[entry.first] += entry.second;
                    boundary_records.insert(boundary_records.end(),
                        new_boundary_records.begin(), new_boundary_records.end());
                } else {
                    page_from = last_ts;
                    consumed_boundary = std::move(new_boundary);
                    consumed_boundary_count = new_boundary_count;
                    boundary_records = std::move(new_boundary_records);
                }
                if (saw_after_snapshot || page.size() < static_cast<std::size_t>(count)) {
                    forward_complete = true;
                    break;
                }
            }
            forward_boundary = std::move(boundary_records);
            const int64_t overlap_from = std::max<int64_t>(
                source->initial_from_msc, std::max(source->ledger.retained_from, now_msc - overlap_ms));
            int64_t tail_from = overlap_from;
            std::unordered_map<std::string, std::size_t> tail_boundary;
            std::size_t tail_boundary_count = 0;
            for (uint32_t page_no = 0; page_no < 100000u; ++page_no) {
                const uint64_t requested = static_cast<uint64_t>(physical_page_size) +
                    tail_boundary_count;
                const int count = static_cast<int>(std::min<uint64_t>(requested,
                    static_cast<uint64_t>(std::numeric_limits<int>::max())));
                RealtimePageRead read = read_realtime_page(symbol, tail_from, count, flags);
                error_code = read.error_code;
                reconnected = reconnected || read.reconnected;
                if (read.fatal) {
                    ok = false;
                    fatal = true;
                    failure_code = 0;
                    break;
                }
                if (!read.ok) {
                    failure_code = error_code;
                    partial = read.partial;
                    upstream_partial = upstream_partial || partial;
                    ok = false;
                    break;
                }
                std::vector<Mt5Tick> page = std::move(read.values);
                if (error_code != 1 && is_transient_read_error(error_code)) {
                    failure_code = error_code;
                    upstream_partial = true;
                }
                if (read.partial)
                    partial = true;
                if (page.empty()) {
                    reconcile_complete = true;
                    break;
                }
                const int64_t last_ts = page.back().time_msc;
                auto remaining_boundary = tail_boundary;
                std::unordered_map<std::string, std::size_t> next_boundary;
                std::size_t next_boundary_count = 0;
                bool delivered_new_boundary = false;
                for (const auto &tick : page) {
                    furthest_seen_ms = std::max(furthest_seen_ms, tick.time_msc);
                    if (tick.time_msc < overlap_from || tick.time_msc > now_msc)
                        continue;
                    if (tick.time_msc < tail_from)
                        continue;
                    if (tick.time_msc == tail_from) {
                        const auto key = tick_payload_key(tick);
                        auto it = remaining_boundary.find(key);
                        if (it != remaining_boundary.end() && it->second != 0) {
                            --it->second;
                            continue;
                        }
                        if (last_ts == tail_from) {
                            ++next_boundary[key];
                            ++next_boundary_count;
                            delivered_new_boundary = true;
                        }
                    } else if (tick.time_msc == last_ts) {
                        ++next_boundary[tick_payload_key(tick)];
                        ++next_boundary_count;
                        delivered_new_boundary = true;
                    }
                    reconcile.push_back(tick);
                    if (reconcile.size() >= kRealtimeEpochTickLimit) {
                        partial = true;
                        budget_exhausted = true;
                        break;
                    }
                }
                if (reconcile.size() >= kRealtimeEpochTickLimit)
                    break;
                if (last_ts < tail_from) {
                    partial = true;
                    upstream_partial = true;
                    reconcile_complete = false;
                    break;
                }
                if (last_ts == tail_from && !delivered_new_boundary) {
                    // The inclusive boundary has been completely consumed;
                    // there is no further page to seek.
                    reconcile_complete = true;
                    break;
                }
                const bool stayed_on_boundary = last_ts == tail_from;
                if (stayed_on_boundary) {
                    tail_boundary_count += next_boundary_count;
                    for (const auto &entry : next_boundary)
                        tail_boundary[entry.first] += entry.second;
                } else {
                    tail_from = last_ts;
                    tail_boundary = std::move(next_boundary);
                    tail_boundary_count = next_boundary_count;
                }
                if (page.size() < static_cast<std::size_t>(count) || last_ts > now_msc) {
                    reconcile_complete = true;
                    break;
                }
            }
            // No partial page (even one with data) spends publication credit.
            // The ledger is poller-owned; do the multiset work outside g_mutex.
            partial = partial || upstream_partial || !ok || !forward_complete || !reconcile_complete;
            const auto head = partial ? std::optional<Mt5Tick>{} : read_tick_head(symbol);
            const auto after = mt5bridge::market::ClockSample::now();
            mt5bridge::market::RealtimeLedger::Update update;
            if (budget_exhausted) {
                update.gap(cursor < 0 ? source->initial_from_msc : std::min(cursor, overlap_from), now_msc);
            } else if (!partial) {
                update = source->ledger.merge(cursor, boundary_snapshot, forward, reconcile,
                    overlap_from, now_msc, std::max(source->initial_from_msc,
                    now_msc - kRealtimeMaxOverlapMs), kRealtimeEpochTickLimit);
            }
            const auto duration_us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - poll_started).count());

            std::lock_guard<std::mutex> lock(g_mutex);
            if (g_runtime_state != RuntimeState::running)
                continue;
            auto current = g_realtime_sources.find(realtime_source_key(symbol.c_str(), flags));
            if (current == g_realtime_sources.end() || current->second.get() != source.get())
                continue;
            source->diagnostics.poll_duration_us = duration_us;
            source->diagnostics.last_mt5_error = failure_code != 0 ? failure_code : (error_code == 1 ? 0 : error_code);
            if (reconnected)
                ++source->diagnostics.reconnects;
            const bool rewrite = update.gap_from >= 0;
            if (rewrite) {
                ++source->diagnostics.history_rewrites;
                source->diagnostics.gap_reason = MT5_GAP_SOURCE_INCONSISTENCY;
                ++source->inconsistency_epoch;
                source->recovery_from_msc = source->recovery_from_msc >= 0
                    ? std::min(source->recovery_from_msc, update.gap_from) : update.gap_from;
                source->recovery_to_msc = std::max(source->recovery_to_msc, update.gap_to);
            }
            const auto &fresh = update.fresh;
            source->clock.observe(fresh.empty() ? nullptr : &fresh.back(), head,
                                  furthest_seen_ms, after);
            if (fatal || update.saturated || budget_exhausted) {
                source->status = MT5_SUBSCRIPTION_FAILED;
                source->diagnostics.status = source->status;
                source->retry_at = std::chrono::steady_clock::time_point{};
                continue;
            }
            if (partial) {
                ++source->consecutive_failures;
                source->diagnostics.consecutive_failures = source->consecutive_failures;
                source->status = MT5_SUBSCRIPTION_RECONNECTING;
                source->diagnostics.status = source->status;
                const uint32_t shift = std::min<uint32_t>(source->consecutive_failures, 5u);
                source->retry_at = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(std::min<uint32_t>(5000u, 100u << shift));
                continue;
            }
            source->consecutive_failures = 0;
            source->diagnostics.consecutive_failures = 0;
            source->retry_at = std::chrono::steady_clock::time_point{};
            source->status = MT5_SUBSCRIPTION_READY;
            source->diagnostics.status = source->status;
            if (!fresh.empty()) {
                const bool grow_overlap = reconnected || rewrite ||
                    source->clock.lag(after) > source->overlap_ms;
                if (grow_overlap)
                    source->overlap_ms = std::min<int64_t>(kRealtimeMaxOverlapMs, source->overlap_ms * 2);
                else if (!reconcile.empty() && source->overlap_ms > kRealtimeMinOverlapMs)
                    source->overlap_ms = std::max<int64_t>(kRealtimeMinOverlapMs, source->overlap_ms / 2);
                for (std::size_t offset = 0; offset < fresh.size();) {
                    const std::size_t count = std::min<std::size_t>(source->max_batch, fresh.size() - offset);
                    RealtimeBatch batch;
                    batch.sequence = source->next_sequence++;
                    batch.ticks.insert(batch.ticks.end(), fresh.begin() + offset,
                                       fresh.begin() + offset + count);
                    source->ring.push_back(std::move(batch));
                    while (source->ring.size() > source->capacity) source->ring.pop_front();
                    offset += count;
                }
            }
            if (!forward_boundary.empty()) {
                // forward_boundary is maintained as a single-timestamp
                // payload multiset.  Late inserts from an older timestamp
                // may be delivered in the same page, but they must never
                // become part of the new cursor or make it move backwards.
                source->cursor_time_msc = forward_boundary.front().time_msc;
                source->cursor_boundary = std::move(forward_boundary);
            }
        }
    }
} catch (...) {
    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto &entry : g_realtime_sources) {
        entry.second->status = MT5_SUBSCRIPTION_FAILED;
        entry.second->diagnostics.status = MT5_SUBSCRIPTION_FAILED;
    }
}

} // namespace

namespace mt5bridge::market {

std::thread detach_poller() {
    g_poller_cv.notify_all();
    return std::move(g_poller);
}

void clear_subscriptions() {
    g_realtime_subscriptions.clear();
    g_subscription_order.clear();
    g_rr_cursor = 0;
    g_realtime_sources.clear();
}

} // namespace mt5bridge::market

extern "C" {

MT5BRIDGE_EXPORT int mt5bridge_subscribe_ticks(const Mt5SubscriptionRequest *request,
                                                Mt5SubscriptionHandle *handle) try {
    if (handle)
        *handle = Mt5SubscriptionHandle{};
    if (!request || !handle || !request->sources || request->source_count == 0 ||
        request->source_count > 1024 || request->reserved[0] != 0 || request->reserved[1] != 0) {
        set_error("valid subscription request and handle are required");
        return -1;
    }
    clear_error();
    const uint32_t interval = request->interval_ms ? request->interval_ms : 250u;
    const uint32_t max_batch = request->max_batch ? request->max_batch : 1024u;
    const uint32_t capacity = request->ring_capacity ? request->ring_capacity : 64u;
    struct PreparedSource { std::string symbol; uint32_t flags; };
    std::vector<PreparedSource> prepared;
    bool needs_default_flags = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_runtime_state != RuntimeState::running) {
            set_error(g_runtime_state == RuntimeState::shutting_down
                          ? "bridge is shutting down"
                          : "bridge not initialized");
            return -1;
        }
        if (interval < 10u || max_batch == 0 || max_batch > 1000000u ||
            max_batch > static_cast<uint32_t>(std::numeric_limits<int>::max()) ||
            capacity == 0 || capacity > 65536u ||
            static_cast<std::uint64_t>(max_batch) * capacity > kRealtimeMaxRetainedTicks ||
            (request->delivery_flags & ~(MT5_DELIVERY_TICK_BATCH | MT5_DELIVERY_COHERENT_SNAPSHOT)) != 0) {
            set_error("invalid subscription limits");
            return -1;
        }
        if (request->stale_after_ms != 0 &&
            (request->delivery_flags & MT5_DELIVERY_COHERENT_SNAPSHOT) == 0) {
            set_error("stale_after_ms requires coherent snapshot delivery");
            return -1;
        }
        if ((request->delivery_flags & MT5_DELIVERY_COHERENT_SNAPSHOT) != 0) {
            set_error("coherent snapshots are not implemented yet");
            return -1;
        }
        prepared.reserve(request->source_count);
        for (size_t index = 0; index < request->source_count; ++index) {
            const auto &source_request = request->sources[index];
            if (!source_request.symbol_utf8 || !*source_request.symbol_utf8 ||
                source_request.reserved != 0 ||
                source_request.flags > static_cast<uint32_t>(std::numeric_limits<int>::max())) {
                set_error("invalid subscription source");
                return -1;
            }
            prepared.push_back(PreparedSource{source_request.symbol_utf8, source_request.flags});
            needs_default_flags = needs_default_flags || source_request.flags == 0;
        }
    }

    // Resolve the default COPY_TICKS_ALL flag without extending the lifecycle
    // mutex across the Python import.  A shutdown racing this phase rejects
    // the admission; the mutation phase below checks the state again.
    if (needs_default_flags) {
        RuntimeCallAdmission call;
        if (!call)
            return -1;
        GilScope gil(true);
        PyRef mt5(PyImport_ImportModule("MetaTrader5"));
        if (!mt5) {
            set_python_error();
            return -1;
        }
        for (auto &prepared_source : prepared)
            if (prepared_source.flags == 0)
                prepared_source.flags = static_cast<uint32_t>(resolve_tick_flags(mt5.get(), 0));
    }

    // All validation and flag resolution above is complete before mutating any
    // shared source or subscription state.
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_runtime_state != RuntimeState::running) {
        set_error(g_runtime_state == RuntimeState::shutting_down
                      ? "bridge is shutting down"
                      : "bridge not initialized");
        return -1;
    }
    for (const auto &prepared_source : prepared) {
        const auto it = g_realtime_sources.find(
            realtime_source_key(prepared_source.symbol.c_str(), prepared_source.flags));
        if (it != g_realtime_sources.end()) {
            const uint32_t effective_batch = std::min(it->second->max_batch, max_batch);
            const uint32_t effective_capacity = std::max(it->second->capacity, capacity);
            if (static_cast<std::uint64_t>(effective_batch) * effective_capacity >
                kRealtimeMaxRetainedTicks) {
                set_error("subscription would exceed retained tick budget");
                return -1;
            }
        }
    }
    RealtimeSubscription subscription;
    const uint64_t subscription_id = g_next_subscription_id++;
    subscription.handle = Mt5SubscriptionHandle{g_runtime_generation, subscription_id};
    subscription.members.reserve(prepared.size());
    const auto reschedule_at = std::chrono::steady_clock::now();
    for (const auto &prepared_source : prepared) {
        const std::string key = realtime_source_key(prepared_source.symbol.c_str(), prepared_source.flags);
        auto source_it = g_realtime_sources.find(key);
        std::shared_ptr<RealtimeSource> source;
        if (source_it == g_realtime_sources.end()) {
            source = std::make_shared<RealtimeSource>();
            source->symbol = prepared_source.symbol;
            source->flags = prepared_source.flags;
            source->interval_ms = interval;
            source->max_batch = max_batch;
            source->capacity = capacity;
            source->initial_from_msc = static_cast<int64_t>(std::chrono::duration_cast<
                std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
            source->next_poll = std::chrono::steady_clock::now();
            g_realtime_sources.emplace(key, source);
        } else {
            source = source_it->second;
            source->interval_ms = std::min(source->interval_ms, interval);
            source->max_batch = std::min(source->max_batch, max_batch);
            source->capacity = std::max(source->capacity, capacity);
            source->next_poll = std::min(source->next_poll,
                                         reschedule_at + std::chrono::milliseconds(interval));
        }
        RealtimeMember member{source, source->next_sequence,
                              static_cast<Mt5SubscriptionStatus>(-1),
                              interval, max_batch, capacity};
        member.delivered_inconsistency_epoch = source->inconsistency_epoch;
        subscription.members.push_back(std::move(member));
    }
    g_realtime_subscriptions.emplace(subscription.handle.id, std::move(subscription));
    g_subscription_order.push_back(subscription_id);
    if (!g_poller.joinable()) {
        g_poller = std::thread(realtime_poller);
    }
    *handle = Mt5SubscriptionHandle{g_runtime_generation, subscription_id};
    g_poller_cv.notify_all();
    return 0;
} catch (...) {
    set_current_exception_error();
    return -1;
}

MT5BRIDGE_EXPORT int mt5bridge_unsubscribe(Mt5SubscriptionHandle handle) try {
    std::lock_guard<std::mutex> lock(g_mutex);
    clear_error();
    if (handle.generation != g_runtime_generation || handle.id == 0) {
        set_error("stale subscription handle");
        return -1;
    }
    const auto it = g_realtime_subscriptions.find(handle.id);
    if (it == g_realtime_subscriptions.end()) {
        set_error("unknown subscription handle");
        return -1;
    }
    g_realtime_subscriptions.erase(it);
    g_subscription_order.erase(std::remove(g_subscription_order.begin(), g_subscription_order.end(), handle.id),
                               g_subscription_order.end());
    if (!g_subscription_order.empty())
        g_rr_cursor %= g_subscription_order.size();
    else
        g_rr_cursor = 0;
    // A source may have no remaining member waiting for its latest rewrite.
    // Drop the coalesced recovery window once all surviving members ack it.
    for (auto &source_entry : g_realtime_sources) {
        auto &source = source_entry.second;
        bool pending = false;
        for (const auto &subscription_entry : g_realtime_subscriptions)
            for (const auto &member : subscription_entry.second.members)
                if (member.source == source &&
                    member.delivered_inconsistency_epoch < source->inconsistency_epoch)
                    pending = true;
        if (!pending) {
            source->recovery_from_msc = -1;
            source->recovery_to_msc = -1;
        }
    }
    for (auto &source_entry : g_realtime_sources) {
        auto &source = source_entry.second;
        uint32_t min_interval = std::numeric_limits<uint32_t>::max();
        uint32_t min_batch = std::numeric_limits<uint32_t>::max();
        uint32_t capacity = 0;
        for (const auto &subscription_entry : g_realtime_subscriptions) {
            for (const auto &member : subscription_entry.second.members) {
                if (member.source != source)
                    continue;
                min_interval = std::min(min_interval, member.interval_ms);
                min_batch = std::min(min_batch, member.max_batch);
                capacity = std::max(capacity, member.capacity);
            }
        }
        if (min_interval != std::numeric_limits<uint32_t>::max()) {
            source->interval_ms = min_interval;
            source->max_batch = min_batch == std::numeric_limits<uint32_t>::max() ? 1024u : min_batch;
            source->capacity = capacity;
        }
    }
    for (auto it_source = g_realtime_sources.begin(); it_source != g_realtime_sources.end();) {
        bool used = false;
        for (const auto &entry : g_realtime_subscriptions)
            for (const auto &member : entry.second.members)
                if (member.source == it_source->second) { used = true; break; }
        if (!used)
            it_source = g_realtime_sources.erase(it_source);
        else
            ++it_source;
    }
    return 0;
} catch (...) {
    set_current_exception_error();
    return -1;
}

MT5BRIDGE_EXPORT int mt5bridge_unsubscribe_all(void) try {
    std::lock_guard<std::mutex> lock(g_mutex);
    clear_error();
    mt5bridge::market::clear_subscriptions();
    return 0;
} catch (...) {
    set_current_exception_error();
    return -1;
}

MT5BRIDGE_EXPORT int mt5bridge_process_events(size_t max_events,
                                               Mt5SubscriptionEventCallback callback,
                                               void *user_data) try {
    if (!callback) {
        set_error("subscription callback is required");
        return -1;
    }
    size_t limit = max_events;
    if (limit == 0) {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (const auto &entry : g_realtime_subscriptions)
            for (const auto &member : entry.second.members)
                limit += member.source->ring.size() + 1u;
    }
    int delivered = 0;
    while (static_cast<size_t>(delivered) < limit) {
        Mt5SubscriptionEvent event{};
        std::vector<Mt5Tick> tick_copy;
        bool found = false;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            const std::size_t subscription_count = g_subscription_order.size();
            for (std::size_t offset = 0; offset < subscription_count; ++offset) {
                const std::size_t index = (g_rr_cursor + offset) % subscription_count;
                const auto sub_it = g_realtime_subscriptions.find(g_subscription_order[index]);
                if (sub_it == g_realtime_subscriptions.end())
                    continue;
                auto &subscription = sub_it->second;
                const std::size_t member_count = subscription.members.size();
                for (std::size_t member_offset = 0; member_offset < member_count; ++member_offset) {
                    const std::size_t member_index =
                        (subscription.member_cursor + member_offset) % member_count;
                    auto &member = subscription.members[member_index];
                    auto &source = member.source;
                    if (member.delivered_status != source->status) {
                        member.delivered_status = source->status;
                        event.type = MT5_SUBSCRIPTION_STATUS;
                        event.status = source->status;
                        event.handle = subscription.handle;
                        event.source_index = static_cast<uint32_t>(member_index);
                        found = true;
                        subscription.member_cursor = (member_index + 1) % member_count;
                        g_rr_cursor = (index + 1) % subscription_count;
                        break;
                    }
                    if (member.delivered_inconsistency_epoch < source->inconsistency_epoch) {
                        event.type = MT5_SUBSCRIPTION_GAP;
                        event.status = source->status;
                        event.handle = subscription.handle;
                        event.source_index = static_cast<uint32_t>(member_index);
                        event.sequence = member.next_sequence;
                        event.gap_reason = MT5_GAP_SOURCE_INCONSISTENCY;
                        event.recovery_from_msc = source->recovery_from_msc;
                        event.recovery_to_msc = source->recovery_to_msc;
                        member.delivered_inconsistency_epoch = source->inconsistency_epoch;
                        member.last_gap_reason = MT5_GAP_SOURCE_INCONSISTENCY;
                        bool all_members_ack = true;
                        for (const auto &subscription_entry : g_realtime_subscriptions)
                            for (const auto &other_member : subscription_entry.second.members)
                                if (other_member.source == source &&
                                    other_member.delivered_inconsistency_epoch < source->inconsistency_epoch)
                                    all_members_ack = false;
                        if (all_members_ack) {
                            source->recovery_from_msc = -1;
                            source->recovery_to_msc = -1;
                        }
                        found = true;
                        subscription.member_cursor = (member_index + 1) % member_count;
                        g_rr_cursor = (index + 1) % subscription_count;
                        break;
                    }
                    if (source->ring.empty())
                        continue;
                    const uint64_t oldest = source->next_sequence -
                        std::min<std::size_t>(member.capacity, source->ring.size());
                    if (member.next_sequence < oldest) {
                        event.type = MT5_SUBSCRIPTION_GAP;
                        event.status = source->status;
                        event.handle = subscription.handle;
                        event.source_index = static_cast<uint32_t>(member_index);
                        event.sequence = oldest;
                        event.dropped = oldest - member.next_sequence;
                        event.gap_reason = MT5_GAP_CONSUMER_OVERFLOW;
                        member.dropped_batches += event.dropped;
                        member.last_gap_reason = MT5_GAP_CONSUMER_OVERFLOW;
                        member.next_sequence = oldest;
                        found = true;
                        subscription.member_cursor = (member_index + 1) % member_count;
                        g_rr_cursor = (index + 1) % subscription_count;
                        break;
                    }
                    for (const auto &batch : source->ring) {
                        if (batch.sequence < member.next_sequence)
                            continue;
                        tick_copy = batch.ticks;
                        event.type = MT5_SUBSCRIPTION_TICK_BATCH;
                        event.status = source->status;
                        event.handle = subscription.handle;
                        event.source_index = static_cast<uint32_t>(member_index);
                        event.sequence = batch.sequence;
                        event.ticks = tick_copy.data();
                        event.count = tick_copy.size();
                        member.next_sequence = batch.sequence + 1;
                        found = true;
                        subscription.member_cursor = (member_index + 1) % member_count;
                        g_rr_cursor = (index + 1) % subscription_count;
                        break;
                    }
                    if (found)
                        break;
                }
                if (found)
                    break;
            }
        }
        if (!found)
            break;
        ++delivered;
        try {
            if (callback(&event, user_data) != 0)
                break;
        } catch (...) {
            set_error("subscription callback threw an exception");
            return -1;
        }
    }
    return delivered;
} catch (...) {
    set_current_exception_error();
    return -1;
}

MT5BRIDGE_EXPORT int mt5bridge_subscription_diagnostics(
    Mt5SubscriptionHandle handle, Mt5SubscriptionDiagnostics *diagnostics) try {
    if (!diagnostics) {
        set_error("diagnostics is required");
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    if (handle.generation != g_runtime_generation) {
        set_error("stale subscription handle");
        return -1;
    }
    const auto it = g_realtime_subscriptions.find(handle.id);
    if (it == g_realtime_subscriptions.end()) {
        set_error("unknown subscription handle");
        return -1;
    }
    if (it->second.members.empty()) {
        set_error("subscription has no sources");
        return -1;
    }
    *diagnostics = it->second.members.front().source->health();
    return 0;
} catch (...) {
    set_current_exception_error();
    return -1;
}

MT5BRIDGE_EXPORT int mt5bridge_subscription_source_diagnostics(
    Mt5SubscriptionHandle handle, uint32_t source_index,
    Mt5SubscriptionDiagnostics *diagnostics) try {
    if (!diagnostics) { set_error("diagnostics is required"); return -1; }
    std::lock_guard<std::mutex> lock(g_mutex);
    if (handle.generation != g_runtime_generation) { set_error("stale subscription handle"); return -1; }
    const auto it = g_realtime_subscriptions.find(handle.id);
    if (it == g_realtime_subscriptions.end()) { set_error("unknown subscription handle"); return -1; }
    if (source_index >= it->second.members.size()) { set_error("source index out of range"); return -1; }
    *diagnostics = it->second.members[source_index].source->health();
    return 0;
} catch (...) {
    set_current_exception_error();
    return -1;
}

} // extern "C"
