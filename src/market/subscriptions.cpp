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

/// \brief Expose a recovered clock warning only to its STATUS callback,
/// including when a pump stops after one event or a callback pumps recursively.
struct CallbackClockNotice {
    static inline thread_local const Mt5SubscriptionEvent *current = nullptr;
    const Mt5SubscriptionEvent *previous;

    /// \brief Nest the borrowed event for the lifetime of the callback.
    explicit CallbackClockNotice(const Mt5SubscriptionEvent *event)
        : previous(std::exchange(current, event)) {}

    /// \brief Restore the enclosing callback even on early return or exception.
    ~CallbackClockNotice() { current = previous; }
};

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
    const uint32_t initial_reconnects = terminal_reconnects();
    uint64_t confirmed_epoch = terminal_epoch();
    uint64_t epoch_start = 1;
    int64_t cursor_time_msc = -1;
    int64_t overlap_ms = 1000;
    mt5bridge::market::RealtimeLedger ledger;
    mt5bridge::market::QuoteClock clock;
    Mt5SubscriptionDiagnostics diagnostics{};
    uint64_t interruption_epoch = 0;
    uint32_t consecutive_failures = 0;
    std::chrono::steady_clock::time_point retry_at{};
    Mt5SubscriptionStatus status = MT5_SUBSCRIPTION_STARTING;
    std::deque<RealtimeBatch> ring;
    std::vector<Mt5Tick> cursor_boundary;
    uint64_t inconsistency_epoch = 0;
    int64_t recovery_from_msc = -1;
    int64_t recovery_to_msc = -1;

    /// \brief A reset anywhere in the terminal invalidates the last clean poll.
    Mt5SubscriptionStatus transport(uint64_t epoch) const {
        return status == MT5_SUBSCRIPTION_FAILED || epoch == confirmed_epoch
            ? status : MT5_SUBSCRIPTION_RECONNECTING;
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
    uint64_t delivered_inconsistency_epoch = 0;
    uint64_t delivered_epoch = terminal_epoch();
    uint64_t delivered_interruption = 0;
    uint64_t delivered_uncertainty = 0;
    std::optional<Mt5Tick> latest;

    /// \brief Preserve an interruption even if the poller recovered between pumps.
    /// Old backlog is data, but cannot supply the live anchor after a reset.
    Mt5SubscriptionStatus delivery_status(uint64_t epoch) const {
        const auto status = source->transport(epoch);
        if (status == MT5_SUBSCRIPTION_READY &&
            (delivered_epoch != epoch || next_sequence < source->epoch_start))
            return MT5_SUBSCRIPTION_RECONNECTING;
        return status;
    }

    /// \brief A shared head is not evidence that this reader received it.
    Mt5SubscriptionDiagnostics health(Mt5SubscriptionHandle handle, uint32_t index) const {
        auto result = source->diagnostics;
        const auto epoch = terminal_epoch();
        result.status = delivery_status(epoch);
        const bool rewrite_pending = delivered_inconsistency_epoch < source->inconsistency_epoch;
        result.gap_reason = rewrite_pending ? MT5_GAP_SOURCE_INCONSISTENCY : MT5_GAP_NONE;
        result.reconnects = terminal_reconnects() - source->initial_reconnects;
        const auto *notice = CallbackClockNotice::current;
        result.history_lag_ms = source->clock.lag();
        if (notice && notice->handle.generation == handle.generation &&
            notice->handle.id == handle.id && notice->source_index == index)
            result.history_lag_ms = MT5_HISTORY_CLOCK_UNCERTAIN;
        if (result.history_lag_ms >= 0) {
            if (!latest)
                result.history_lag_ms = MT5_HISTORY_NO_TICK;
            else if (result.status != MT5_SUBSCRIPTION_READY || next_sequence < source->next_sequence ||
                     rewrite_pending || !source->clock.matches(*latest))
                result.history_lag_ms = MT5_HISTORY_HEAD_UNVERIFIED;
        }
        return result;
    }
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
    bool fatal = false;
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
    result.error_code = mt5_last_error_code(mt5.get());
    if (!ticks || ticks.get() == Py_None || result.error_code != 1) {
        if (is_ipc_error(result.error_code))
            reinitialize_terminal(mt5.get());
        return result;
    }
    if (!copy_ticks_array(ticks.get(), &result.values)) {
        PyErr_Clear();
        result.error_code = 0;
        result.fatal = true;
        return result;
    }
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

/// \brief One traversal. Only a complete forward boundary may replace the source cursor.
struct RealtimePass {
    std::vector<Mt5Tick> rows;
    std::vector<Mt5Tick> boundary;
    int64_t newest_seen = -1;
    TickBucket missing;
    int error = 0;
    bool complete = false;
    bool fatal = false;
    bool exhausted = false;
};

/// \brief Traverse an inclusive range, subtracting only prior occurrences at the page anchor.
/// \param boundary Last committed bucket for forward paging; empty for an independent tail read.
/// \note History arriving during IPC belongs to the next epoch. Neither pass publishes directly.
RealtimePass read_pass(const std::string &symbol, uint32_t flags, int64_t from,
                       int64_t until, uint32_t page_size, std::vector<Mt5Tick> boundary) {
    RealtimePass pass;
    pass.boundary = std::move(boundary);
    for (uint32_t page_no = 0; page_no < 100000u; ++page_no) {
        const auto count = static_cast<int>(std::min<std::size_t>(
            page_size + pass.boundary.size(), std::numeric_limits<int>::max()));
        auto read = read_realtime_page(symbol, from, count, flags);
        pass.error = read.error_code == 1 ? 0 : read.error_code;
        if (!read.ok) {
            pass.fatal = read.fatal;
            break;
        }
        int64_t last = from - 1;
        for (const auto &tick : read.values) {
            pass.newest_seen = std::max(pass.newest_seen, tick.time_msc);
            if (tick.time_msc >= from && tick.time_msc <= until)
                last = std::max(last, tick.time_msc);
        }
        const bool beyond = pass.newest_seen > until;
        if (!read.values.empty() && last < from && !beyond)
            break;

        TickBucket consumed;
        for (const auto &tick : pass.boundary)
            ++consumed[tick_payload_key(tick)];
        if (last > from)
            pass.boundary.clear();
        const auto before = pass.rows.size();
        for (const auto &tick : read.values) {
            if (tick.time_msc < from || tick.time_msc > until)
                continue;
            if (tick.time_msc == from && match_occurrence(consumed, tick_payload_key(tick)))
                continue;
            if (tick.time_msc == last)
                pass.boundary.push_back(tick);
            pass.rows.push_back(tick);
            if (pass.rows.size() >= kRealtimeEpochTickLimit ||
                pass.boundary.size() > kRealtimeEpochTickLimit) {
                pass.exhausted = true;
                return pass;
            }
        }
        // Even a successful empty reply closes the inclusive bucket. Check
        // its remaining credits before terminating either traversal.
        const bool short_page = read.values.size() < static_cast<std::size_t>(count);
        if (from <= until && complete_tick_bucket(short_page, pass.newest_seen, from))
            pass.missing.merge(consumed);
        if (beyond || pass.rows.size() == before || short_page) {
            pass.complete = true;
            break;
        }
        from = last;
    }
    return pass;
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

            const auto poll_started = std::chrono::steady_clock::now();
            const auto now_msc = static_cast<int64_t>(std::chrono::duration_cast<
                std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
            const int64_t first = cursor >= 0 ? cursor :
                (source->initial_from_msc >= 0 ? source->initial_from_msc
                    : std::max<int64_t>(0, now_msc - static_cast<int64_t>(interval) * 4));
            const int64_t overlap_from = std::max<int64_t>(
                source->initial_from_msc, std::max(source->ledger.retained_from, now_msc - overlap_ms));
            const uint32_t page_size = std::max<uint32_t>(1024u, max_batch);
            const auto epoch = terminal_epoch();
            auto forward = read_pass(symbol, flags, first, now_msc, page_size, boundary_snapshot);
            const auto tail = read_pass(symbol, flags, overlap_from, now_msc, page_size, {});
            // Only the ledger spends publication credit, and only on a clean pair of reads.
            const bool budget_exhausted = forward.exhausted || tail.exhausted;
            const auto head = forward.complete && tail.complete ? read_tick_head(symbol) : std::optional<Mt5Tick>{};
            const bool partial = !forward.complete || !tail.complete || terminal_epoch() != epoch;
            const auto after = mt5bridge::market::ClockSample::now();
            mt5bridge::market::RealtimeLedger::Update update;
            if (budget_exhausted) {
                update.gap(cursor < 0 ? source->initial_from_msc : std::min(cursor, overlap_from), now_msc);
            } else if (partial) {
                // Crossing the anchor completes that bucket even if a later page fails.
                if (forward.complete || forward.newest_seen > first)
                    source->ledger.note_interrupted_loss(update, boundary_snapshot, forward.rows,
                                                        forward.missing, first, now_msc);
                if (!tail.missing.empty())
                    update.gap(overlap_from, now_msc);
            } else {
                update = source->ledger.merge(first, boundary_snapshot, forward.rows, tail.rows,
                    overlap_from, now_msc, std::max(source->initial_from_msc,
                    now_msc - kRealtimeMaxOverlapMs), kRealtimeEpochTickLimit,
                    forward.missing, tail.missing);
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
            source->diagnostics.last_mt5_error = tail.error ? tail.error : forward.error;
            const bool rewrite = update.gap_from >= 0;
            if (rewrite) {
                ++source->diagnostics.history_rewrites;
                ++source->inconsistency_epoch;
                source->recovery_from_msc = source->recovery_from_msc >= 0
                    ? std::min(source->recovery_from_msc, update.gap_from) : update.gap_from;
                source->recovery_to_msc = std::max(source->recovery_to_msc, update.gap_to);
            }
            const auto &fresh = update.fresh;
            source->clock.observe(fresh.empty() ? nullptr : &fresh.back(), head,
                                  std::max(forward.newest_seen, tail.newest_seen), after);
            if (forward.fatal || tail.fatal || update.saturated || budget_exhausted) {
                source->status = MT5_SUBSCRIPTION_FAILED;
                source->retry_at = std::chrono::steady_clock::time_point{};
                continue;
            }
            if (partial) {
                if (!source->consecutive_failures)
                    ++source->interruption_epoch;
                ++source->consecutive_failures;
                source->diagnostics.consecutive_failures = source->consecutive_failures;
                source->status = MT5_SUBSCRIPTION_RECONNECTING;
                const uint32_t shift = std::min<uint32_t>(source->consecutive_failures, 5u);
                source->retry_at = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(std::min<uint32_t>(5000u, 100u << shift));
                continue;
            }
            source->consecutive_failures = 0;
            source->diagnostics.consecutive_failures = 0;
            source->retry_at = std::chrono::steady_clock::time_point{};
            source->status = MT5_SUBSCRIPTION_READY;
            const bool reconnected = source->confirmed_epoch != epoch;
            if (reconnected) {
                source->confirmed_epoch = epoch;
                source->epoch_start = source->next_sequence;
            }
            if (!fresh.empty()) {
                const bool grow_overlap = reconnected || rewrite ||
                    source->clock.lag(after) > source->overlap_ms;
                if (grow_overlap)
                    source->overlap_ms = std::min<int64_t>(kRealtimeMaxOverlapMs, source->overlap_ms * 2);
                else if (!tail.rows.empty() && source->overlap_ms > kRealtimeMinOverlapMs)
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
            if (!forward.boundary.empty()) {
                // forward.boundary is maintained as a single-timestamp
                // payload multiset.  Late inserts from an older timestamp
                // may be delivered in the same page, but they must never
                // become part of the new cursor or make it move backwards.
                source->cursor_time_msc = forward.boundary.front().time_msc;
                source->cursor_boundary = std::move(forward.boundary);
            }
        }
    }
} catch (...) {
    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto &entry : g_realtime_sources)
        entry.second->status = MT5_SUBSCRIPTION_FAILED;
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
        if (source->status != MT5_SUBSCRIPTION_RECONNECTING)
            member.delivered_interruption = source->interruption_epoch;
        if (source->clock.lag() != MT5_HISTORY_CLOCK_UNCERTAIN)
            member.delivered_uncertainty = source->clock.uncertainty_epoch();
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
        bool clock_notice = false;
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
                    const auto epoch = terminal_epoch();
                    auto status = member.delivery_status(epoch);
                    member.delivered_epoch = epoch;
                    // A recovered partial poll owes each reader its transient
                    // STATUS. Clock uncertainty instead repeats the actual
                    // transport status with -2 available during the callback.
                    if (status == MT5_SUBSCRIPTION_READY &&
                        member.delivered_status != MT5_SUBSCRIPTION_RECONNECTING &&
                        member.delivered_interruption != source->interruption_epoch)
                        status = MT5_SUBSCRIPTION_RECONNECTING;
                    member.delivered_interruption = source->interruption_epoch;
                    clock_notice = member.delivered_uncertainty != source->clock.uncertainty_epoch();
                    member.delivered_uncertainty = source->clock.uncertainty_epoch();
                    if (member.delivered_status != status || clock_notice) {
                        member.delivered_status = status;
                        event.type = MT5_SUBSCRIPTION_STATUS;
                        event.status = status;
                        event.handle = subscription.handle;
                        event.source_index = static_cast<uint32_t>(member_index);
                        found = true;
                        subscription.member_cursor = (member_index + 1) % member_count;
                        g_rr_cursor = (index + 1) % subscription_count;
                        break;
                    }
                    if (member.delivered_inconsistency_epoch < source->inconsistency_epoch) {
                        event.type = MT5_SUBSCRIPTION_GAP;
                        event.status = status;
                        event.handle = subscription.handle;
                        event.source_index = static_cast<uint32_t>(member_index);
                        event.sequence = member.next_sequence;
                        event.gap_reason = MT5_GAP_SOURCE_INCONSISTENCY;
                        event.recovery_from_msc = source->recovery_from_msc;
                        event.recovery_to_msc = source->recovery_to_msc;
                        member.delivered_inconsistency_epoch = source->inconsistency_epoch;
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
                        event.status = status;
                        event.handle = subscription.handle;
                        event.source_index = static_cast<uint32_t>(member_index);
                        event.sequence = oldest;
                        event.dropped = oldest - member.next_sequence;
                        event.gap_reason = MT5_GAP_CONSUMER_OVERFLOW;
                        member.dropped_batches += event.dropped;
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
                        event.status = status;
                        event.handle = subscription.handle;
                        event.source_index = static_cast<uint32_t>(member_index);
                        event.sequence = batch.sequence;
                        event.ticks = tick_copy.data();
                        event.count = tick_copy.size();
                        member.next_sequence = batch.sequence + 1;
                        if (!member.latest || tick_copy.back().time_msc >= member.latest->time_msc)
                            member.latest = tick_copy.back();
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
            CallbackClockNotice notice(clock_notice ? &event : nullptr);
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
    *diagnostics = it->second.members.front().health(handle, 0);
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
    *diagnostics = it->second.members[source_index].health(handle, source_index);
    return 0;
} catch (...) {
    set_current_exception_error();
    return -1;
}

} // extern "C"
