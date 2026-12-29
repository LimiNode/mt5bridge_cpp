#pragma once

/// \file market/bars.hpp
/// \brief Replayable events over rechecked terminal M1 and M5 windows.

#include <mt5bridge/client.hpp>

#include <cmath>
#include <cstring>
#include <utility>

namespace mt5bridge::market {

/// \brief A later terminal open, not passage of local time, proves closure.
enum class BarChange { opened, updated, closed, corrected };

/// \brief Stable key is symbol, timeframe and value.time (seconds).
struct BarEvent {
    std::string symbol;
    int32_t timeframe;
    BarChange change;
    Mt5Rate value;
};

/// \brief Preserve the last accepted window on incomplete or non-overlapping reads.
enum class BarStatus { accepted, unproven, gap, stale, new_session };

/// \brief One atomic application of a confirmed terminal window to local state.
struct BarUpdate {
    BarStatus status;
    std::vector<BarEvent> events;
};

/// \brief Persist with downstream state. All but the last retained row have been closed.
struct BarCheckpoint {
    std::string symbol;
    int32_t timeframe;
    std::vector<Mt5Rate> retained;
};

/// \brief One bounded terminal series. Does not mix synthetic bars or infer session calendars.
class TerminalBars {
    /// \brief Maximum request span and retained correction horizon, in rows.
    static constexpr std::size_t limit = 4096;
    BarCheckpoint state_;

    /// \brief Input timestamps on Mt5Rate are seconds, unlike query arguments.
    int64_t seconds() const { return static_cast<int64_t>(state_.timeframe) * 60; }

    /// \brief Reject holes, duplicate opens and malformed values, including in checkpoints.
    bool contiguous(const std::vector<Mt5Rate> &rows) const {
        if (rows.size() > limit)
            return false;
        int64_t previous = -1;
        for (const auto &row : rows) {
            if (row.time < 0 || row.time > INT64_MAX / 1000 || row.time % seconds() ||
                (previous >= 0 && row.time - previous != seconds()) ||
                row.reserved || row.tick_volume < 0 || row.real_volume < 0 ||
                !std::isfinite(row.open) || !std::isfinite(row.close) ||
                !std::isfinite(row.high) || !std::isfinite(row.low) ||
                row.high < (std::max)(row.open, row.close) ||
                row.low > (std::min)(row.open, row.close))
                return false;
            previous = row.time;
        }
        return true;
    }

    /// \brief Validate the full input before emitting any change. An explicit session
    /// reset abandons the previous tail without claiming that it was closed.
    BarUpdate read(Client &client, int64_t from_ms, int64_t to_ms, bool new_session) {
        const auto period = seconds() * 1000;
        if (from_ms < 0 || from_ms % period || to_ms < from_ms ||
            (to_ms - from_ms) / period >= static_cast<int64_t>(limit))
            throw std::invalid_argument("invalid terminal bar window");
        const auto &old = state_.retained;
        if (!old.empty()) {
            const auto prior = old.back().time * 1000;
            if (to_ms < prior || (new_session && from_ms <= prior))
                return {BarStatus::stale, {}};
            if (!new_session && from_ms > prior)
                return {BarStatus::gap, {}};
        }
        const auto result = client.query_rates_range(state_.symbol, state_.timeframe, from_ms, to_ms);
        const auto &rows = result.values;
        if (!result.complete() || rows.empty() || rows.front().time != from_ms / 1000 ||
            rows.back().time != (to_ms / period) * seconds())
            return {BarStatus::unproven, {}};
        if (!contiguous(rows))
            return {BarStatus::gap, {}};

        BarUpdate update{new_session ? BarStatus::new_session : BarStatus::accepted, {}};
        auto emit = [&](BarChange change, const Mt5Rate &row) {
            update.events.push_back({state_.symbol, state_.timeframe, change, row});
        };
        auto next = new_session ? std::vector<Mt5Rate>{} : old;
        for (const auto &row : rows) {
            if (!next.empty() && row.time < next.front().time)
                continue; // Outside retained evidence: never re-emit a historical close.
            if (next.empty() || row.time > next.back().time) {
                if (!next.empty())
                    emit(BarChange::closed, next.back());
                next.push_back(row);
                emit(BarChange::opened, row);
                continue;
            }
            const auto i = static_cast<std::size_t>((row.time - next.front().time) / seconds());
            auto &known = next.at(i);
            if (std::memcmp(&known, &row, sizeof(row)) != 0) {
                known = row;
                emit(i + 1 == next.size() ? BarChange::updated : BarChange::corrected, row);
            }
        }
        if (next.size() > limit)
            next.erase(next.begin(), next.end() - limit);
        state_.retained = std::move(next);
        return update;
    }

public:
    /// \brief Start with a symbol and timeframe or resume an application-owned checkpoint.
    explicit TerminalBars(BarCheckpoint state) : state_(std::move(state)) {
        if (state_.symbol.empty() || state_.symbol.find('\0') != std::string::npos ||
            (state_.timeframe != 1 && state_.timeframe != 5) || !contiguous(state_.retained))
            throw std::invalid_argument("invalid M1/M5 series or checkpoint");
    }

    /// \brief Inclusive ms range; start at a bar boundary, overlap the previous tail.
    BarUpdate poll(Client &owner, int64_t from_ms, int64_t to_ms) {
        return read(owner, from_ms, to_ms, false);
    }

    /// \brief Explicitly accept a discontinuity after independent session verification.
    BarUpdate start_session(Client &owner, int64_t from_ms, int64_t to_ms) {
        return read(owner, from_ms, to_ms, true);
    }

    /// \brief Retain field values, not the in-memory representation of this C++ object.
    BarCheckpoint checkpoint() const { return state_; }
};

} // namespace mt5bridge::market
