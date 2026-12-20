#pragma once

/// \file file_journal_store_test_support.hpp
/// \brief Declares the test-build-only observer for actual account-lock contention.

#include <mt5bridge/dispatch/file_journal_store.hpp>

#include <functional>

namespace mt5bridge {

/// \brief Observes contention without providing or replacing the lease mutex.
struct WindowsSingleWriterLeaseTestAccess {
    /// \brief Simulates a revoked capability without releasing the OS lock early.
    static void revoke(WindowsSingleWriterLease &lease) { lease.ready_ = false; }

    /// \brief Per-thread fault injection point after successful write-through replacement.
    inline static thread_local void (*after_commit)(const OperationRecord &) = nullptr;

    /// \brief Process-stop probes after B3A fact or B3C preparation/publication writes.
    inline static thread_local void (*after_opening_write)(const char *) = nullptr;

    /// \brief Installs a notification after failed try_lock, before blocking lock.
    /// \param lease Real Windows lease used by the concurrency regression.
    /// \param hook Notification only; must not invoke lease or journal operations.
    /// \note Test builds only. Set/reset before starting or after joining workers.
    static void set_contention_hook(WindowsSingleWriterLease &lease,
                                    std::function<void()> hook);
};

} // namespace mt5bridge
