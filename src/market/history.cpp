/// \file history.cpp
/// \brief Bounded tick pagination and repeated terminal rate observations.

#include "python_market.hpp"
#include "realtime_ledger.hpp"
#include "runtime/call_admission.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <thread>
#include <unordered_map>
#include <utility>

/// \struct Mt5TickBuffer
/// \brief Owns a contiguous tick result and its diagnostic snapshot inside the DLL.
struct Mt5TickBuffer {
    std::vector<Mt5Tick> values;       ///< Tick values exposed through the C accessors.
    Mt5FetchDiagnostics diagnostics{}; ///< Recovery diagnostics for the completed query.
};

/// \struct Mt5RateBuffer
/// \brief Owns a contiguous rate result and its diagnostic snapshot inside the DLL.
struct Mt5RateBuffer {
    std::vector<Mt5Rate> values;       ///< Rate values exposed through the C accessors.
    Mt5FetchDiagnostics diagnostics{}; ///< Recovery diagnostics for the completed query.
    Mt5RateCoverageV1 coverage{};      ///< Immutable V1 range-coverage evidence.
};

namespace {
using namespace mt5bridge::market;
using namespace mt5bridge::runtime;

thread_local Mt5FetchDiagnostics g_last_fetch_diagnostics{};
thread_local bool g_last_fetch_fatal_error = false;

/// \brief Clears the calling thread's latest market-data diagnostics.
void clear_fetch_diagnostics() {
    g_last_fetch_diagnostics = Mt5FetchDiagnostics{};
    g_last_fetch_fatal_error = false;
}

/// \brief Marks the current history request as stopped by a non-recoverable error.
void mark_fetch_fatal() { g_last_fetch_fatal_error = true; }

/// \brief Saves market-data diagnostics for retrieval after a failed query.
void save_fetch_diagnostics(const Mt5FetchDiagnostics &diagnostics) {
    g_last_fetch_diagnostics = diagnostics;
}

/// \brief Resolves an MT5 timeframe to its bar period in seconds.
/// \param timeframe Numeric MetaTrader TIMEFRAME_* value.
/// \return Period in seconds, or zero when the value is not recognized.
int64_t timeframe_period_seconds(int32_t timeframe) {
    switch (timeframe) {
    case 1: return 60;
    case 2: return 2LL * 60;
    case 3: return 3LL * 60;
    case 4: return 4LL * 60;
    case 5: return 5LL * 60;
    case 6: return 6LL * 60;
    case 10: return 10LL * 60;
    case 12: return 12LL * 60;
    case 15: return 15LL * 60;
    case 20: return 20LL * 60;
    case 30: return 30LL * 60;
    case 16385: return 60LL * 60;
    case 16386: return 2LL * 60 * 60;
    case 16387: return 3LL * 60 * 60;
    case 16388: return 4LL * 60 * 60;
    case 16390: return 6LL * 60 * 60;
    case 16392: return 8LL * 60 * 60;
    case 16396: return 12LL * 60 * 60;
    // D1/W1/MN1 use broker/session calendar boundaries rather than fixed
    // Unix periods.  Leave them unproven until a calendar-aware contract exists.
    case 16408:
    case 32769:
    case 49153:
        return 0;
    default: return 0;
    }
}

/// \brief Filters rate rows and records their raw timestamp envelope.
/// \param values Converted rows returned by MetaTrader.
/// \param request Original inclusive range.
/// \param[out] filtered Rows whose open time lies in the requested range.
/// \param[in,out] coverage Coverage record whose observed envelope is updated.
/// \return False when a timestamp cannot be represented as Unix milliseconds.
bool prepare_rate_observation(const std::vector<Mt5Rate> &values,
                              const Mt5RatesRequest *request,
                              std::vector<Mt5Rate> *filtered,
                              Mt5RateCoverageV1 *coverage) {
    if (!request || !filtered || !coverage)
        return false;
    filtered->clear();
    filtered->reserve(values.size());
    coverage->observed_from_msc = -1;
    coverage->observed_to_msc = -1;
    constexpr int64_t kMillisecondsPerSecond = 1000;
    for (const auto &value : values) {
        if (value.time < 0 || value.time > std::numeric_limits<int64_t>::max() /
                                  kMillisecondsPerSecond) {
            set_error("MetaTrader returned an invalid rate timestamp");
            return false;
        }
        const int64_t time_msc = value.time * kMillisecondsPerSecond;
        if (coverage->observed_from_msc < 0 || time_msc < coverage->observed_from_msc)
            coverage->observed_from_msc = time_msc;
        if (coverage->observed_to_msc < 0 || time_msc > coverage->observed_to_msc)
            coverage->observed_to_msc = time_msc;
        if (time_msc >= request->from_msc && time_msc <= request->to_msc)
            filtered->push_back(value);
    }
    return true;
}

/// \brief Tests timeframe-aware boundary coverage for a filtered rate result.
/// \param request Original inclusive range.
/// \param values Rows retained inside the requested range.
/// \param coverage Raw timestamp envelope observed from MetaTrader.
/// \return True only when both aligned boundaries are evidenced.
bool rate_coverage_proven(const Mt5RatesRequest *request,
                           const std::vector<Mt5Rate> &values,
                           const Mt5RateCoverageV1 &coverage) {
    if (!request || values.empty() || coverage.observed_from_msc < 0 ||
        coverage.observed_to_msc < 0)
        return false;
    const int64_t period_seconds = timeframe_period_seconds(request->timeframe);
    if (period_seconds <= 0)
        return false;
    const int64_t period_msc = period_seconds * 1000;
    const int64_t from_remainder = request->from_msc % period_msc;
    const int64_t first_index = request->from_msc / period_msc +
        (from_remainder ? 1 : 0);
    if (first_index > std::numeric_limits<int64_t>::max() / period_msc)
        return false;
    const int64_t expected_from = first_index * period_msc;
    const int64_t expected_to = (request->to_msc / period_msc) * period_msc;
    if (expected_from > expected_to)
        return false;
    bool has_expected_from = false;
    bool has_expected_to = false;
    for (const auto &value : values) {
        const int64_t time_msc = value.time * 1000;
        has_expected_from = has_expected_from || time_msc == expected_from;
        has_expected_to = has_expected_to || time_msc == expected_to;
    }
    return coverage.observed_from_msc <= expected_from &&
           coverage.observed_to_msc >= expected_to && has_expected_from && has_expected_to;
}

/// \brief Compares the stable range evidence used by two rate observations.
/// \param left First observation coverage.
/// \param right Second observation coverage.
/// \return True when both observations have the same immutable V1 evidence.
bool same_rate_coverage(const Mt5RateCoverageV1 &left, const Mt5RateCoverageV1 &right) {
    return left.version == right.version && left.state == right.state &&
           left.requested_from_msc == right.requested_from_msc &&
           left.requested_to_msc == right.requested_to_msc &&
           left.observed_from_msc == right.observed_from_msc &&
           left.observed_to_msc == right.observed_to_msc;
}

/// \brief Validates the common symbol and timestamp range contract.
/// \param symbol Null-terminated UTF-8 symbol name.
/// \param from_msc Inclusive range start as Unix milliseconds.
/// \param to_msc Inclusive range end as Unix milliseconds.
/// \return True when all arguments satisfy the public preconditions.
bool valid_range(const char *symbol, int64_t from_msc, int64_t to_msc) {
    if (!symbol || !*symbol) {
        set_error("symbol_utf8 is required");
        return false;
    }
    if (from_msc < 0 || to_msc < from_msc) {
        set_error("invalid time range");
        return false;
    }
    return true;
}

/// \brief Maximum number of ticks requested from Python in one bounded page.
constexpr int kTickPageSize = 65536;
/// \brief Maximum number of additional short-page probes before ending a read.
constexpr uint32_t kShortPageProbes = 2;
/// \brief Maximum number of partial pages accepted while recovering history.
constexpr uint32_t kPartialPageLimit = 3;
/// \brief Minimum requested range that activates progressive history bootstrap.
constexpr int64_t kTickBootstrapTriggerMs = 30LL * 24LL * 60LL * 60LL * 1000LL;
/// \brief Initial backward step used by progressive history synchronization probes.
constexpr int64_t kTickBootstrapInitialStepMs = 366LL * 24LL * 60LL * 60LL * 1000LL;
/// \brief Smallest backward step used after a probe reports no frontier movement.
constexpr int64_t kTickBootstrapMinimumStepMs = 30LL * 24LL * 60LL * 60LL * 1000LL;
/// \brief Maximum unobserved gap accepted when confirming a first available tick.
///
/// A target probe can only prove that the terminal exposes a suffix.  Limiting
/// the gap that may be treated as a clean weekend/holiday boundary prevents a
/// stale, distant suffix from masquerading as coverage of the requested
/// frontier.  Larger gaps remain retry-exhausted until a probe actually moves
/// the frontier to the requested start.
constexpr int64_t kTickBootstrapMaximumAnchorGapMs = kTickBootstrapMinimumStepMs;
/// \brief Maximum number of synchronization probes in one historical query.
constexpr uint32_t kTickBootstrapProbeLimit = 16;
/// \brief Consecutive stalled probes allowed at the smallest adaptive step.
constexpr uint32_t kTickBootstrapNoProgressLimit = 3;

/// \brief Invokes a native consumer without allowing exceptions across the C ABI.
/// \param callback Consumer function to invoke.
/// \param ticks Borrowed transient tick array.
/// \param count Number of ticks in the array.
/// \param user_data Opaque consumer context.
/// \return Consumer status, or -1 when it throws.
int invoke_tick_callback(Mt5TickChunkCallback callback, const Mt5Tick *ticks, size_t count,
                         void *user_data) {
    try {
        return callback(ticks, count, user_data);
    } catch (...) {
        set_error("tick consumer threw an exception");
        return -1;
    }
}

/// \brief Fetches one bounded tick page with history warm-up retries.
/// \param mt5 Borrowed MetaTrader5 module.
/// \param symbol Null-terminated UTF-8 symbol name.
/// \param from_msc Inclusive page start as Unix milliseconds.
/// \param flags Effective COPY_TICKS_* filter.
/// \param count Maximum number of ticks to request from MetaTrader 5.
/// \param[out] page Destination vector replaced with the returned page.
/// \param[in,out] diagnostics Optional recovery counters to update.
/// \param[out] partial Receives true when MT5 attached a transient error to returned data.
/// \return True after a valid array response, including an empty array.
/// \note Python None is treated as transient because it commonly accompanies history warm-up.
bool copy_ticks_page(PyObject *mt5, const char *symbol, int64_t from_msc, int flags, int count,
                     std::vector<Mt5Tick> *page, Mt5FetchDiagnostics *diagnostics,
                     bool *partial, bool *transient_failure = nullptr,
                     uint32_t max_attempts = 3) {
    if (partial)
        *partial = false;
    if (transient_failure)
        *transient_failure = false;
    max_attempts = std::max<uint32_t>(1, max_attempts);
    for (uint32_t attempt = 1; attempt <= max_attempts; ++attempt) {
        if (diagnostics)
            ++diagnostics->attempts;
        PyRef from(make_datetime(from_msc));
        if (!from) {
            mark_fetch_fatal();
            set_python_error();
            return false;
        }
        PyRef ticks(PyObject_CallMethod(mt5, "copy_ticks_from", "sOii", symbol, from.get(),
                                        count, flags));
        if (ticks && ticks.get() != Py_None) {
            if (!copy_ticks_array(ticks.get(), page)) {
                mark_fetch_fatal();
                set_error("MetaTrader5 returned an unsupported tick layout");
                return false;
            }
            const int code = mt5_last_error_code(mt5);
            if (diagnostics && code != 1)
                diagnostics->last_mt5_error = code;
            const bool transient_page = is_partial_read_error(code);
            if (partial)
                *partial = transient_page;
            if (transient_page) {
                if (diagnostics)
                    diagnostics->history_warmup_detected = 1;
                if (is_ipc_error(code) && reinitialize_terminal(mt5) && diagnostics)
                    ++diagnostics->reconnects;
                if (attempt < max_attempts) {
                    if (diagnostics)
                        ++diagnostics->retries;
                    std::this_thread::sleep_for(std::chrono::milliseconds(50u << (attempt - 1)));
                    continue;
                }
                if (transient_failure)
                    *transient_failure = true;
            }
            return true;
        }
        if (PyErr_Occurred())
            PyErr_Clear();
        const int code = mt5_last_error_code(mt5);
        if (diagnostics && code != 1)
            diagnostics->last_mt5_error = code;
        if (!is_transient_read_error(code)) {
            mark_fetch_fatal();
            if (diagnostics)
                diagnostics->history_warmup_detected = 0;
            set_error("MetaTrader5 tick request failed");
            return false;
        }
        if (attempt < max_attempts) {
            if (diagnostics)
                diagnostics->history_warmup_detected = 1;
            if (is_ipc_error(code) && reinitialize_terminal(mt5) && diagnostics)
                ++diagnostics->reconnects;
            if (diagnostics)
                ++diagnostics->retries;
            std::this_thread::sleep_for(std::chrono::milliseconds(50u << (attempt - 1)));
        } else {
            if (transient_failure)
                *transient_failure = true;
            if (diagnostics)
                diagnostics->history_warmup_detected = 1;
        }
    }
    return false;
}

/// \brief Progressively warms a deep tick-history request before pagination.
/// \param request Symbol and inclusive historical range.
/// \param flags Effective COPY_TICKS_* filter.
/// \param[in,out] diagnostics Recovery counters to update.
/// \return True when the requested frontier was positively observed and confirmed,
/// or when no bootstrap is needed.
/// \note Probe rows are deliberately discarded; the normal lossless paginator remains
/// authoritative for the returned range and its exact boundary multiplicity.
/// \warning The bounded probe budget fails closed when the terminal keeps returning the
/// same oldest observable tick without moving the synchronization frontier.
bool bootstrap_tick_history(const Mt5TicksRequest *request, int flags,
                            Mt5FetchDiagnostics *diagnostics) {
    if (!request || request->to_msc - request->from_msc < kTickBootstrapTriggerMs)
        return true;

    const auto now = std::chrono::system_clock::now();
    const auto now_msc = std::chrono::duration_cast<std::chrono::milliseconds>(
        now.time_since_epoch()).count();
    int64_t search_cursor = std::min(request->to_msc, static_cast<int64_t>(now_msc));
    if (search_cursor <= request->from_msc)
        return true;

    int64_t step = kTickBootstrapInitialStepMs;
    uint32_t stalled = 0;
    // A clean empty response may move the search cursor, but it is never
    // synchronization evidence.  Only a positive tick observation can move
    // this confirmed frontier and make a target-anchor confirmation possible.
    std::optional<int64_t> confirmed_frontier;
    std::optional<int64_t> target_confirmation;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    std::chrono::milliseconds backoff(100);
    for (uint32_t probe_no = 0; probe_no < kTickBootstrapProbeLimit; ++probe_no) {
        if (std::chrono::steady_clock::now() >= deadline) {
            set_error("MetaTrader tick history bootstrap time budget exhausted");
            return false;
        }
        const int64_t distance = std::max<int64_t>(0, search_cursor - request->from_msc);
        const int64_t effective_step = std::min(step, distance);
        const int64_t candidate = search_cursor - effective_step;
        std::vector<Mt5Tick> probe;
        bool partial = false;
        bool transient_failure = false;
        bool probe_ok = false;
        {
            RuntimeCallAdmission call;
            if (!call) {
                mark_fetch_fatal();
                return false;
            }
            GilScope gil(true);
            PyRef mt5(PyImport_ImportModule("MetaTrader5"));
            if (!mt5) {
                mark_fetch_fatal();
                set_python_error();
                return false;
            }
            // One physical probe is deliberately scoped to one runtime call.
            // Backoff and the next probe happen after the admission/GIL scope.
            probe_ok = copy_ticks_page(mt5.get(), request->symbol_utf8, candidate, flags, 1,
                                       &probe, diagnostics, &partial, &transient_failure, 1);
        }
        if (!probe_ok && !transient_failure)
            return false;
        // CopyTicksFrom may return rows older than the requested anchor.  Such
        // rows are not positive evidence that this probe reached its candidate.
        std::vector<Mt5Tick> valid_probe;
        valid_probe.reserve(probe.size());
        for (const auto &tick : probe) {
            if (tick.time_msc >= candidate)
                valid_probe.push_back(tick);
        }
        if (!probe_ok || partial) {
            if (diagnostics)
                diagnostics->history_warmup_detected = 1;
            target_confirmation.reset();
            ++stalled;
        } else if (valid_probe.empty()) {
            // A clean empty response may move only the bounded search cursor.
            // It does not prove that the candidate is covered: MT5 can return
            // an empty page while its local history is still warming up.
            if (diagnostics)
                diagnostics->history_warmup_detected = 1;
            target_confirmation.reset();
            if (candidate < search_cursor) {
                search_cursor = candidate;
                stalled = 0;
                if (step < kTickBootstrapInitialStepMs) {
                    const int64_t doubled = step > kTickBootstrapInitialStepMs / 2
                                                ? kTickBootstrapInitialStepMs
                                                : step * 2;
                    step = std::min(kTickBootstrapInitialStepMs, doubled);
                }
                backoff = std::chrono::milliseconds(100);
            } else {
                ++stalled;
            }
        } else {
            int64_t oldest = std::numeric_limits<int64_t>::max();
            for (const auto &tick : valid_probe)
                oldest = std::min(oldest, tick.time_msc);
            confirmed_frontier = confirmed_frontier
                                     ? std::min(*confirmed_frontier, oldest)
                                     : std::optional<int64_t>(oldest);
            if (oldest < search_cursor) {
                if (diagnostics)
                    diagnostics->history_warmup_detected = 1;
                search_cursor = oldest;
                stalled = 0;
                if (oldest <= request->from_msc) {
                    search_cursor = request->from_msc;
                    target_confirmation = oldest;
                } else if (candidate == request->from_msc) {
                    // The first available tick may legitimately be later than
                    // the requested start (weekend/holiday gap).  Confirm
                    // that same oldest tick at the requested anchor before
                    // allowing pagination to claim the frontier was reached.
                    target_confirmation = oldest;
                } else {
                    target_confirmation.reset();
                }
                if (step < kTickBootstrapInitialStepMs) {
                    const int64_t doubled = step > kTickBootstrapInitialStepMs / 2
                                                ? kTickBootstrapInitialStepMs
                                                : step * 2;
                    step = std::min(kTickBootstrapInitialStepMs, doubled);
                }
                if (std::chrono::steady_clock::now() >= deadline) {
                    set_error("MetaTrader tick history bootstrap time budget exhausted");
                    return false;
                }
                std::this_thread::sleep_for(backoff);
                backoff = std::chrono::milliseconds(100);
                continue;
            }

            if (diagnostics)
                diagnostics->history_warmup_detected = 1;
            if (candidate == request->from_msc) {
                const bool bounded_anchor_gap =
                    oldest >= request->from_msc &&
                    oldest - request->from_msc <= kTickBootstrapMaximumAnchorGapMs;
                if (bounded_anchor_gap) {
                    if (confirmed_frontier && target_confirmation &&
                        *target_confirmation == oldest)
                        return true;
                    target_confirmation = oldest;
                } else {
                    target_confirmation.reset();
                }
            } else {
                target_confirmation.reset();
            }
            ++stalled;
        }

        if (step > kTickBootstrapMinimumStepMs) {
            step = std::max(kTickBootstrapMinimumStepMs, step / 2);
            stalled = 0;
        }
        if (step == kTickBootstrapMinimumStepMs && stalled >= kTickBootstrapNoProgressLimit) {
            set_error("MetaTrader tick history bootstrap made no progress");
            return false;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            set_error("MetaTrader tick history bootstrap time budget exhausted");
            return false;
        }
        std::this_thread::sleep_for(backoff);
        backoff = std::min(std::chrono::milliseconds(1000), backoff * 2);
    }

    set_error("MetaTrader tick history bootstrap probe budget exhausted");
    return false;
}

/// \brief Visits an inclusive tick range using lossless, bounded pagination.
/// \tparam Consumer Callable accepting `(const Mt5Tick*, size_t)` and returning int.
/// \param request Symbol, inclusive range, and tick flags.
/// \param[in,out] diagnostics Optional recovery counters to update.
/// \param consume Consumer invoked outside the Python GIL critical section.
/// \return True after complete traversal; false on fetch, progress, or consumer failure.
template <typename Consumer>
bool visit_ticks_range(const Mt5TicksRequest *request, Mt5FetchDiagnostics *diagnostics,
                       Consumer consume) {
    int flags = 0;
    {
        RuntimeCallAdmission call;
        if (!call) {
            mark_fetch_fatal();
            return false;
        }
        GilScope gil(true);
        PyRef mt5(PyImport_ImportModule("MetaTrader5"));
        if (!mt5) {
            mark_fetch_fatal();
            set_python_error();
            return false;
        }
        flags = resolve_tick_flags(mt5.get(), request->flags);
    }
    if (!bootstrap_tick_history(request, flags, diagnostics))
        return false;

    int64_t cursor_msc = request->from_msc;
    std::unordered_map<std::string, std::size_t> consumed_boundary;
    std::size_t consumed_boundary_count = 0;
    uint32_t short_page_confirmations = 0;
    uint32_t partial_page_count = 0;
    for (;;) {
        std::vector<Mt5Tick> page;
        bool page_ok = false;
        bool partial_page = false;
        int page_size = kTickPageSize;
        if (consumed_boundary_count >
            static_cast<std::size_t>(std::numeric_limits<int>::max() - kTickPageSize)) {
            mark_fetch_fatal();
            set_error("too many ticks share one timestamp");
            return false;
        }
        page_size += static_cast<int>(consumed_boundary_count);
        {
            RuntimeCallAdmission call;
            if (!call) {
                mark_fetch_fatal();
                return false;
            }
            GilScope gil(true);
            PyRef mt5(PyImport_ImportModule("MetaTrader5"));
            if (!mt5) {
                mark_fetch_fatal();
                set_python_error();
                return false;
            }
            page_ok = copy_ticks_page(mt5.get(), request->symbol_utf8, cursor_msc, flags,
                                      page_size, &page, diagnostics, &partial_page);
        }
        if (!page_ok)
            return false;
        if (page.empty()) {
            if (partial_page) {
                set_error("MetaTrader returned no ticks during history recovery");
                return false;
            }
            if (short_page_confirmations >= kShortPageProbes)
                break;
            ++short_page_confirmations;
            std::this_thread::sleep_for(std::chrono::milliseconds(50u));
            continue;
        }
        if (partial_page) {
            // A non-empty page paired with a transient status is only a
            // provisional observation.  Do not publish it or move the cursor:
            // the next inclusive read must replay the same boundary after MT5
            // finishes synchronization.
            ++partial_page_count;
            if (partial_page_count > kPartialPageLimit) {
                set_error("MetaTrader history remained partial after recovery");
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50u));
            continue;
        }

        std::vector<Mt5Tick> deliver;
        deliver.reserve(page.size());
        const int64_t last_timestamp = page.back().time_msc;
        // Matching is destructive only for this page.  Keep the persistent
        // boundary intact so a third (or later) inclusive reread can still
        // match every occurrence that was consumed at this timestamp.
        auto remaining_consumed = consumed_boundary;
        std::unordered_map<std::string, std::size_t> next_boundary;
        std::size_t next_boundary_count = 0;
        for (const Mt5Tick &tick : page) {
            if (tick.time_msc < request->from_msc || tick.time_msc > request->to_msc)
                continue;
            if (tick.time_msc < cursor_msc)
                continue;
            if (tick.time_msc == cursor_msc) {
                const auto key = tick_payload_key(tick);
                auto it = remaining_consumed.find(key);
                if (it != remaining_consumed.end() && it->second != 0) {
                    --it->second;
                    continue;
                }
                // A boundary is retained only while traversal remains at the
                // same timestamp.  Late records at the old timestamp must be
                // delivered, but must not leak into the next timestamp's
                // boundary state.
                if (last_timestamp == cursor_msc) {
                    ++next_boundary[key];
                    ++next_boundary_count;
                }
            } else if (tick.time_msc == last_timestamp) {
                ++next_boundary[tick_payload_key(tick)];
                ++next_boundary_count;
            }
            deliver.push_back(tick);
        }
        const bool made_progress = !deliver.empty();
        if (!deliver.empty() && consume(deliver.data(), deliver.size()) != 0) {
            mark_fetch_fatal();
            return false;
        }

        // Confirmation probes prove stability only after a page with no new
        // accepted ticks. Any progress means history may still be warming up.
        if (made_progress)
            short_page_confirmations = 0;

        // copy_ticks_from is inclusive. Keep the timestamp and payload
        // multiplicity at its boundary; adding one millisecond would lose
        // tied ticks, while positional skipping would lose reordered ticks.
        const bool short_page = page.size() < static_cast<std::size_t>(page_size);
        if (last_timestamp < cursor_msc) {
            mark_fetch_fatal();
            set_error("MetaTrader returned ticks before the active cursor");
            return false;
        }
        if (last_timestamp == cursor_msc && next_boundary_count == 0) {
            if (short_page) {
                if (short_page_confirmations >= kShortPageProbes)
                    break;
                ++short_page_confirmations;
                std::this_thread::sleep_for(std::chrono::milliseconds(50u));
                continue;
            }
            mark_fetch_fatal();
            set_error("MetaTrader returned a non-progressing tick page");
            return false;
        }
        const bool stayed_on_boundary = last_timestamp == cursor_msc;
        cursor_msc = last_timestamp;
        if (stayed_on_boundary) {
            consumed_boundary_count += next_boundary_count;
            for (const auto &entry : next_boundary)
                consumed_boundary[entry.first] += entry.second;
        } else {
            consumed_boundary = std::move(next_boundary);
            consumed_boundary_count = next_boundary_count;
        }
        partial_page_count = 0;
        if (short_page) {
            if (last_timestamp > request->to_msc || short_page_confirmations >= kShortPageProbes)
                break;
            ++short_page_confirmations;
            std::this_thread::sleep_for(std::chrono::milliseconds(50u));
        } else {
            short_page_confirmations = 0;
        }
    }
    return true;
}

} // namespace

extern "C" {

MT5BRIDGE_EXPORT int mt5bridge_query_ticks(const Mt5TicksRequest *request,
                                            Mt5TickBuffer **result) try {
    if (result)
        *result = nullptr;
    clear_fetch_diagnostics();
    if (!result || !request || request->reserved != 0 ||
        request->flags > static_cast<uint32_t>(std::numeric_limits<int>::max()) ||
        !valid_range(request->symbol_utf8, request->from_msc, request->to_msc))
        return -1;
    clear_error();
    auto buffer = std::make_unique<Mt5TickBuffer>();
    const auto append = [&buffer](const Mt5Tick *ticks, std::size_t count) {
        buffer->values.insert(buffer->values.end(), ticks, ticks + count);
        return 0;
    };
    if (!visit_ticks_range(request, &buffer->diagnostics, append)) {
        buffer->diagnostics.status = g_last_fetch_fatal_error
                                         ? MT5_FETCH_FATAL_ERROR
                                         : (buffer->diagnostics.history_warmup_detected
                                                ? (buffer->values.empty()
                                                       ? MT5_FETCH_RETRY_EXHAUSTED
                                                       : MT5_FETCH_PARTIAL)
                                                : MT5_FETCH_FATAL_ERROR);
        if (g_last_error.empty()) {
            if (buffer->diagnostics.status != MT5_FETCH_FATAL_ERROR)
                set_error("MetaTrader5 history is unavailable after retries");
            else
                set_error("MetaTrader5 tick query failed");
        }
        save_fetch_diagnostics(buffer->diagnostics);
        return -1;
    }
    buffer->diagnostics.status = buffer->values.empty() ? MT5_FETCH_EMPTY
                                                          : MT5_FETCH_COMPLETE;
    buffer->diagnostics.complete = 1;
    save_fetch_diagnostics(buffer->diagnostics);
    *result = buffer.release();
    return 0;
} catch (...) {
    set_current_exception_error();
    return -1;
}

MT5BRIDGE_EXPORT const Mt5Tick *mt5bridge_tick_buffer_data(const Mt5TickBuffer *buffer) {
    return buffer && !buffer->values.empty() ? buffer->values.data() : nullptr;
}

MT5BRIDGE_EXPORT size_t mt5bridge_tick_buffer_size(const Mt5TickBuffer *buffer) {
    return buffer ? buffer->values.size() : 0;
}

MT5BRIDGE_EXPORT void mt5bridge_tick_buffer_free(Mt5TickBuffer *buffer) { delete buffer; }

MT5BRIDGE_EXPORT int mt5bridge_tick_buffer_diagnostics(const Mt5TickBuffer *buffer,
                                                       Mt5FetchDiagnostics *diagnostics) {
    if (!buffer || !diagnostics)
        return -1;
    *diagnostics = buffer->diagnostics;
    return 0;
}

MT5BRIDGE_EXPORT int mt5bridge_copy_ticks_range(const Mt5TicksRequest *request,
                                                size_t chunk_size,
                                                Mt5TickChunkCallback callback,
                                                void *user_data) try {
    clear_fetch_diagnostics();
    if (!request || request->reserved != 0 ||
        request->flags > static_cast<uint32_t>(std::numeric_limits<int>::max()) ||
        !valid_range(request->symbol_utf8, request->from_msc, request->to_msc) ||
        !callback || chunk_size == 0) {
        set_error("callback and chunk_size are required");
        return -1;
    }
    clear_error();

    const auto deliver = [=](const Mt5Tick *ticks, std::size_t count) {
        for (std::size_t offset = 0; offset < count; offset += chunk_size) {
            const std::size_t length = std::min(chunk_size, count - offset);
            if (invoke_tick_callback(callback, ticks + offset, length, user_data) != 0) {
                if (g_last_error.empty())
                    set_error("tick consumer cancelled delivery");
                return -1;
            }
        }
        return 0;
    };
    Mt5FetchDiagnostics diagnostics{};
    if (visit_ticks_range(request, &diagnostics, deliver)) {
        diagnostics.status = MT5_FETCH_COMPLETE;
        diagnostics.complete = 1;
        save_fetch_diagnostics(diagnostics);
        return 0;
    }
    diagnostics.status = g_last_fetch_fatal_error
                             ? MT5_FETCH_FATAL_ERROR
                             : (diagnostics.history_warmup_detected
                                    ? MT5_FETCH_RETRY_EXHAUSTED
                                    : MT5_FETCH_FATAL_ERROR);
    save_fetch_diagnostics(diagnostics);
    if (g_last_error.empty())
        set_error("MetaTrader5 history is unavailable after retries");
    return -1;
} catch (...) {
    set_current_exception_error();
    return -1;
}

MT5BRIDGE_EXPORT int mt5bridge_query_rates(const Mt5RatesRequest *request,
                                            Mt5RateBuffer **result) try {
    if (result)
        *result = nullptr;
    clear_fetch_diagnostics();
    if (!result || !request || request->reserved != 0 ||
        !valid_range(request->symbol_utf8, request->from_msc, request->to_msc))
        return -1;
    clear_error();
    RuntimeCallAdmission call;
    if (!call)
        return -1;
    GilScope gil(true);
    const auto yield_for = [&](std::chrono::milliseconds delay) {
        gil.release();
        call.suspend();
        std::this_thread::sleep_for(delay);
        call.resume();
        gil.acquire();
    };
    const int status = [&]() {
        PyRef mt5(PyImport_ImportModule("MetaTrader5"));
        if (!mt5) {
            set_python_error();
            Mt5FetchDiagnostics diagnostics{};
            diagnostics.status = MT5_FETCH_FATAL_ERROR;
            save_fetch_diagnostics(diagnostics);
            return -1;
        }
        auto buffer = std::make_unique<Mt5RateBuffer>();
        buffer->coverage.version = MT5BRIDGE_RATE_COVERAGE_V1_VERSION;
        buffer->coverage.state = MT5_RATE_COVERAGE_UNPROVEN;
        buffer->coverage.requested_from_msc = request->from_msc;
        buffer->coverage.requested_to_msc = request->to_msc;
        buffer->coverage.observed_from_msc = -1;
        buffer->coverage.observed_to_msc = -1;
        constexpr uint32_t kRateRecoveryFailures = 3;
        constexpr uint32_t kRateConfirmationProbes = 2;
        std::vector<Mt5Rate> candidate_values;
        Mt5RateCoverageV1 candidate_coverage{};
        bool have_candidate = false;
        bool saw_values = false;
        uint32_t recovery_failures = 0;
        uint32_t confirmation_probes = 0;
        for (;;) {
            if (recovery_failures >= kRateRecoveryFailures ||
                confirmation_probes >= kRateConfirmationProbes)
                break;
            ++buffer->diagnostics.attempts;
            PyRef from(make_datetime(request->from_msc));
            PyRef to(make_datetime(request->to_msc));
            if (!from || !to) {
                set_python_error();
                save_fetch_diagnostics(buffer->diagnostics);
                return -1;
            }
            PyRef rates(PyObject_CallMethod(mt5.get(), "copy_rates_range", "siOO",
                                             request->symbol_utf8, request->timeframe,
                                             from.get(), to.get()));
            if (rates && rates.get() != Py_None) {
                std::vector<Mt5Rate> current_values;
                if (!copy_rates_array(rates.get(), &current_values)) {
                    set_error("MetaTrader5 returned an unsupported rate layout");
                    buffer->diagnostics.status = MT5_FETCH_FATAL_ERROR;
                    save_fetch_diagnostics(buffer->diagnostics);
                    return -1;
                }
                std::vector<Mt5Rate> filtered_values;
                Mt5RateCoverageV1 current_coverage = buffer->coverage;
                if (!prepare_rate_observation(current_values, request, &filtered_values,
                                              &current_coverage)) {
                    buffer->diagnostics.status = MT5_FETCH_FATAL_ERROR;
                    save_fetch_diagnostics(buffer->diagnostics);
                    return -1;
                }
                const int code = mt5_last_error_code(mt5.get());
                if (code != 1)
                    buffer->diagnostics.last_mt5_error = code;
                if (is_partial_read_error(code)) {
                    saw_values = saw_values || !current_values.empty();
                    buffer->diagnostics.history_warmup_detected = 1;
                    ++recovery_failures;
                    if (recovery_failures >= kRateRecoveryFailures)
                        break;
                    if (is_ipc_error(code) && reinitialize_terminal(mt5.get()))
                        ++buffer->diagnostics.reconnects;
                    ++buffer->diagnostics.retries;
                    yield_for(std::chrono::milliseconds(50u << (recovery_failures - 1)));
                    continue;
                }
                saw_values = saw_values || !current_values.empty();
                if (!have_candidate) {
                    candidate_values = std::move(filtered_values);
                    candidate_coverage = current_coverage;
                    buffer->values = candidate_values;
                    buffer->coverage = current_coverage;
                    have_candidate = true;
                    ++buffer->diagnostics.retries;
                    yield_for(std::chrono::milliseconds(50u));
                    continue;
                }
                const bool stable = candidate_values.size() == filtered_values.size() &&
                    same_rate_coverage(candidate_coverage, current_coverage) &&
                    (filtered_values.empty() ||
                     std::memcmp(candidate_values.data(), filtered_values.data(),
                                 filtered_values.size() * sizeof(Mt5Rate)) == 0);
                buffer->values = std::move(filtered_values);
                buffer->coverage = current_coverage;
                if (stable) {
                    const bool covered = rate_coverage_proven(request, buffer->values,
                                                               buffer->coverage);
                    buffer->coverage.state = covered ? MT5_RATE_COVERAGE_PROVEN
                                                      : MT5_RATE_COVERAGE_UNPROVEN;
                    buffer->diagnostics.status = covered ? MT5_FETCH_COMPLETE
                                                          : MT5_FETCH_PARTIAL;
                    buffer->diagnostics.complete = covered ? 1u : 0u;
                    save_fetch_diagnostics(buffer->diagnostics);
                    *result = buffer.release();
                    return 0;
                }
                candidate_values = buffer->values;
                candidate_coverage = buffer->coverage;
                ++confirmation_probes;
                if (confirmation_probes < kRateConfirmationProbes) {
                    ++buffer->diagnostics.retries;
                    yield_for(std::chrono::milliseconds(50u));
                }
                continue;
            }
            if (PyErr_Occurred())
                PyErr_Clear();
            const int code = mt5_last_error_code(mt5.get());
            if (code != 1)
                buffer->diagnostics.last_mt5_error = code;
            if (!is_transient_read_error(code)) {
                set_error("MetaTrader5 rate request failed");
                buffer->diagnostics.status = MT5_FETCH_FATAL_ERROR;
                save_fetch_diagnostics(buffer->diagnostics);
                return -1;
            }
            buffer->diagnostics.history_warmup_detected = 1;
            ++recovery_failures;
            if (recovery_failures >= kRateRecoveryFailures)
                break;
            if (is_ipc_error(code) && reinitialize_terminal(mt5.get()))
                ++buffer->diagnostics.reconnects;
            ++buffer->diagnostics.retries;
            yield_for(std::chrono::milliseconds(50u << (recovery_failures - 1)));
        }
        buffer->diagnostics.status = saw_values ? MT5_FETCH_PARTIAL : MT5_FETCH_RETRY_EXHAUSTED;
        save_fetch_diagnostics(buffer->diagnostics);
        set_error("MetaTrader5 history is unavailable after retries");
        return -1;
    }();
    return status;
} catch (...) {
    set_current_exception_error();
    return -1;
}

MT5BRIDGE_EXPORT const Mt5Rate *mt5bridge_rate_buffer_data(const Mt5RateBuffer *buffer) {
    return buffer && !buffer->values.empty() ? buffer->values.data() : nullptr;
}

MT5BRIDGE_EXPORT size_t mt5bridge_rate_buffer_size(const Mt5RateBuffer *buffer) {
    return buffer ? buffer->values.size() : 0;
}

MT5BRIDGE_EXPORT void mt5bridge_rate_buffer_free(Mt5RateBuffer *buffer) { delete buffer; }

MT5BRIDGE_EXPORT int mt5bridge_rate_buffer_diagnostics(const Mt5RateBuffer *buffer,
                                                       Mt5FetchDiagnostics *diagnostics) {
    if (!buffer || !diagnostics)
        return -1;
    *diagnostics = buffer->diagnostics;
    return 0;
}

MT5BRIDGE_EXPORT int mt5bridge_rate_buffer_coverage_v1(const Mt5RateBuffer *buffer,
                                                       Mt5RateCoverageV1 *coverage) {
    if (!buffer || !coverage)
        return -1;
    *coverage = buffer->coverage;
    return 0;
}

MT5BRIDGE_EXPORT int mt5bridge_last_fetch_diagnostics(Mt5FetchDiagnostics *diagnostics) {
    if (!diagnostics)
        return -1;
    *diagnostics = g_last_fetch_diagnostics;
    return 0;
}

} // extern "C"
