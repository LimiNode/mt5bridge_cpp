#pragma once

/// \file quote_clock.hpp
/// \brief Separate a readable history window from a corroborated latest quote.

#include <mt5bridge/market/realtime.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <optional>

namespace mt5bridge::market {

/// \brief Host UTC is comparable to a source timestamp only under a stable local clock.
struct ClockSample {
    int64_t utc_ms;
    int64_t steady_ms;

    /// \brief Capture both clocks at one observation, not at callback delivery.
    static ClockSample now() {
        using namespace std::chrono;
        return {duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count(),
                duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count()};
    }
};

/// \brief Physical-source evidence. Neither a local receive time nor a timer is a quote.
class QuoteClock {
    /// \brief Detect a wall-time discontinuity, not a tolerance on quote freshness.
    static constexpr int64_t max_clock_step_ms = 250;
    ClockSample origin_;
    std::optional<Mt5Tick> latest_;
    int64_t verdict_ = MT5_HISTORY_NO_TICK;
    uint64_t uncertainty_epoch_ = 0;
    bool clock_step_ = false;

    /// \brief Detect steps across and during polls, even in a quiet market.
    bool stepped(ClockSample now) const {
        const auto drift = (now.utc_ms - origin_.utc_ms) - (now.steady_ms - origin_.steady_ms);
        return drift > max_clock_step_ms || drift < -max_clock_step_ms;
    }

    /// \brief Remember the transition until each reader has received its status.
    void uncertain() {
        if (verdict_ != MT5_HISTORY_CLOCK_UNCERTAIN)
            ++uncertainty_epoch_;
        verdict_ = MT5_HISTORY_CLOCK_UNCERTAIN;
    }

public:
    /// \brief A new source starts a new pair of clock observations.
    explicit QuoteClock(ClockSample origin = ClockSample::now()) : origin_(origin) {}

    /// \brief Count entries into uncertainty, not polls while the clock remains suspect.
    uint64_t uncertainty_epoch() const { return uncertainty_epoch_; }

    /// \brief Compare every field: two payloads can share a millisecond.
    bool matches(const Mt5Tick &tick) const {
        return latest_ && std::memcmp(&tick, &*latest_, sizeof(Mt5Tick)) == 0;
    }

    /// \brief Observe only committed rows. Do not refresh age on late backfill or a replay.
    void observe(const Mt5Tick *last, const std::optional<Mt5Tick> &head,
                 int64_t furthest_seen_ms, ClockSample after) {
        if (last && (!latest_ || last->time_msc >= latest_->time_msc))
            latest_ = *last;
        clock_step_ = clock_step_ || stepped(after);
        if (clock_step_ || furthest_seen_ms > after.utc_ms ||
            (head && head->time_msc > after.utc_ms)) {
            uncertain();
        } else if (!latest_) {
            verdict_ = MT5_HISTORY_NO_TICK;
        } else if (!head || !matches(*head) ||
                   furthest_seen_ms > latest_->time_msc) {
            verdict_ = MT5_HISTORY_HEAD_UNVERIFIED;
        } else {
            verdict_ = 0;
        }
    }

    /// \brief Age even after leaving the tail. A step invalidates this generation.
    int64_t lag(ClockSample at = ClockSample::now()) {
        if (stepped(at)) {
            clock_step_ = true;
            uncertain();
        }
        if (verdict_ != 0)
            return verdict_;
        const auto projected = origin_.utc_ms + (at.steady_ms - origin_.steady_ms);
        return std::max(projected, at.utc_ms) - latest_->time_msc;
    }
};

} // namespace mt5bridge::market
