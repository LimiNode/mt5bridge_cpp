#pragma once

/// \file managed_execution_trace.hpp
/// \brief Test-only diagnostics for a single synchronous, one-shot dispatch.

#if defined(MT5BRIDGE_INTERNAL_TESTING)
#include <cstdint>
#include <cstdio>
#include <utility>

namespace mt5bridge::trade {

/// \brief Collect only stages and timings; never log account keys or Python payloads.
struct ManagedExecutionTrace {
    const char *admission = "not_entered";
    const char *transport = "not_entered";
    int probes = 0;
    int matched = 0;
    std::pair<std::int64_t, std::int64_t> before{-1, -1};
    std::pair<std::int64_t, std::int64_t> send{-1, -1};

    /// \brief Print only after the call or refusal, outside the freshness-critical region.
    void report() const {
        std::fprintf(stderr, "dispatch admission=%s snapshot_ms=%lld tick_ms=%lld "
                     "account_matches=%d/%d transport=%s snapshot_ms=%lld tick_ms=%lld\n",
                     admission, static_cast<long long>(before.first), static_cast<long long>(before.second),
                     matched, probes, transport, static_cast<long long>(send.first),
                     static_cast<long long>(send.second));
    }
};

/// \brief Synchronous dispatch and all its account probes execute on this worker thread.
inline thread_local ManagedExecutionTrace execution_trace;

} // namespace mt5bridge::trade
#endif
