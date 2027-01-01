#pragma once

/// \file realtime_ledger.hpp
/// \brief Reconciles clean, inclusive forward and tail reads for one physical source.

#include <mt5bridge/market/ticks.h>

#include <algorithm>
#include <cstddef>
#include <string>
#include <unordered_map>
#include <vector>

namespace mt5bridge::market {

/// \brief Binary identity of an ABI tick, including all price, flag and volume bits.
/// \note Mt5Tick is a packed sequence of 8- and 4-byte fields with zero reserved data.
inline std::string tick_payload_key(const Mt5Tick &tick) {
    return std::string(reinterpret_cast<const char *>(&tick), sizeof(tick));
}

/// \brief One inclusive page must account for each occurrence, in any tie order.
using TickBucket = std::unordered_map<std::string, std::size_t>;

/// \brief Only a full inclusive page ending inside a tie can still rotate its prefix.
inline bool complete_tick_bucket(bool short_page, int64_t newest, int64_t anchor) {
    return short_page || newest > anchor;
}

/// \brief Match one old occurrence. Unmatched keys remain evidence of a shortfall.
inline bool match_occurrence(TickBucket &remaining, const std::string &key) {
    const auto it = remaining.find(key);
    if (it == remaining.end())
        return false;
    if (--it->second == 0)
        remaining.erase(it);
    return true;
}

/// \brief Publication high-water marks are independent of the forward page cursor.
/// Only the poller accesses this state, never a consumer or the Python adapter.
class RealtimeLedger {
    /// \brief Track equal payloads by ordinal, not by their position within a page.
    struct Counts {
        int64_t time = 0;
        std::size_t published = 0;
        std::size_t visible = 0;
        std::size_t forward = 0;
        std::size_t tail = 0;
        bool added_on_forward = false;
    };

    std::unordered_map<std::string, Counts> counts_;
    int64_t newest_published_ = -1;

public:
    /// \brief Earliest safe anchor after pruning; a backward clock adjustment
    /// must not resurrect old publications through an expanded tail.
    int64_t retained_from = 0;

    /// \brief Output for a single epoch. A gap exposes an inclusive repair range.
    struct Update {
        std::vector<Mt5Tick> fresh;
        int64_t gap_from = -1;
        int64_t gap_to = -1;
        bool saturated = false;

        /// \brief Coalesce changed rows without losing the outer boundaries.
        void gap(int64_t from, int64_t to) {
            gap_from = gap_from < 0 ? from : std::min(gap_from, from);
            gap_to = std::max(gap_to, to);
        }
    };

    /// \brief Remember only proven losses when a later read fails. Do not
    /// spend credits, admit new rows or advance the committed boundary.
    void note_interrupted_loss(Update &result, const std::vector<Mt5Tick> &boundary,
                               const std::vector<Mt5Tick> &rows, const TickBucket &missing,
                               int64_t first, int64_t until) {
        TickBucket actual;
        for (const auto &tick : boundary)
            ++actual[tick_payload_key(tick)];
        // The tail may have already published more rows at the same anchor.
        // A completed forward read verifies those too, even if the tail fails.
        for (const auto &loss : missing) {
            const auto it = actual.find(loss.first);
            if (it == actual.end() || it->second < loss.second) {
                result.gap(first, until);
                continue;
            }
            it->second -= loss.second;
        }
        for (const auto &tick : rows) {
            if (tick.time_msc != first)
                continue;
            const auto key = tick_payload_key(tick);
            if (missing.count(key))
                result.gap(first, until);
            ++actual[key];
        }
        for (auto &row : counts_) {
            auto &c = row.second;
            if (c.time != first || first > until)
                continue;
            const auto remaining = std::min(actual[row.first], c.published);
            if (remaining < c.visible || (remaining > c.visible && c.time < newest_published_))
                result.gap(c.time, std::max(c.time, newest_published_));
            c.visible = remaining;
        }
    }

    /// \brief Publish max(forward, tail) minus the already published multiplicity.
    /// \param boundary Publication credits already subtracted by inclusive forward paging.
    /// \param forward_missing Credits absent on the page completing a forward bucket.
    /// \param tail_missing Same check for a multi-page overlap.
    /// \param keep_from Lower bound of the widest possible next tail.
    /// \note On saturation the source must stop; forgetting outstanding credits
    /// would turn the next inclusive read into a fresh publication.
    Update merge(int64_t cursor, const std::vector<Mt5Tick> &boundary,
                 const std::vector<Mt5Tick> &forward, const std::vector<Mt5Tick> &tail,
                 int64_t tail_from, int64_t until, int64_t keep_from, std::size_t limit,
                 const TickBucket &forward_missing = {}, const TickBucket &tail_missing = {}) {
        Update result;
        retained_from = std::max(retained_from, keep_from);
        for (auto it = counts_.begin(); it != counts_.end();) {
            // A tail-only row may still be ahead of the forward cursor even
            // after a long pause. Keep it until BOTH readers have passed it.
            if (it->second.time < retained_from && it->second.time < cursor)
                it = counts_.erase(it);
            else
                ++it;
        }
        for (const auto &tick : boundary)
            ++counts_.at(tick_payload_key(tick)).forward;
        auto observe = [&](const std::vector<Mt5Tick> &rows, bool is_tail) {
            for (const auto &tick : rows) {
                auto &c = counts_[tick_payload_key(tick)];
                if (counts_.size() > limit) {
                    result.saturated = true;
                    return;
                }
                c.time = tick.time_msc;
                auto &ordinal = is_tail ? c.tail : c.forward;
                if (!is_tail)
                    c.added_on_forward = true;
                if (++ordinal > c.published) {
                    ++c.published;
                    result.fresh.push_back(tick);
                }
            }
        };
        observe(forward, false);
        if (!result.saturated)
            observe(tail, true);
        if (result.saturated) {
            result.fresh.clear();
            result.gap(cursor < 0 ? retained_from : std::min(cursor, tail_from), until);
            return result;
        }
        // Credits prevent replay, but are not evidence of presence. Keep
        // the previous image until both passes have been compared with it.
        for (const auto &loss : forward_missing) {
            auto &c = counts_.at(loss.first);
            c.forward -= loss.second;
            // A row added then withdrawn within this traversal is itself
            // contradictory. Older occurrences are checked against visibility below.
            if (c.added_on_forward)
                result.gap(c.time, std::max(c.time, newest_published_));
        }
        for (const auto &loss : tail_missing) {
            auto &c = counts_.at(loss.first);
            c.tail -= loss.second;
            result.gap(c.time, std::max(c.time, newest_published_));
        }
        // After subtracting missing credits, forward counts actual rows.
        // A restored occurrence can disappear again before this epoch's tail.
        for (auto &row : counts_) {
            auto &c = row.second;
            const bool in_tail = c.time >= tail_from;
            if (c.time <= until && (in_tail || c.time >= cursor)) {
                // Outside the tail, even a replay at the same cursor can
                // restore an occurrence without a new publication.
                const auto seen = in_tail ? c.tail : c.forward;
                const bool anchor_shrank = c.time == cursor && c.forward < c.visible;
                if (anchor_shrank || seen < c.visible || seen < c.forward ||
                    (seen > c.visible && c.time < newest_published_))
                    result.gap(c.time, std::max(c.time, newest_published_));
                c.visible = seen;
            }
            c.forward = c.tail = 0;
            c.added_on_forward = false;
        }
        const auto earlier = [](const Mt5Tick &a, const Mt5Tick &b) {
            return a.time_msc < b.time_msc;
        };
        if (!std::is_sorted(result.fresh.begin(), result.fresh.end(), earlier))
            std::stable_sort(result.fresh.begin(), result.fresh.end(), earlier);
        if (!result.fresh.empty())
            newest_published_ = std::max(newest_published_, result.fresh.back().time_msc);
        return result;
    }
};

} // namespace mt5bridge::market
