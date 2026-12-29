#pragma once

/// \file managed_runtime.hpp
/// \brief Runtime adapter for one leased manager session.

#include "managed_open_capability_collector.hpp"
#include "python_dispatch_transport.hpp"

#include <mt5bridge/reconciliation/observation_coordinator.hpp>

#include <functional>
#include <optional>

namespace mt5bridge::runtime {

/// \brief Interpreter adapter bound to one runtime generation. No retained Python references.
class ManagedRuntime final : public ObservationProvider, public CurrentAccountProbe,
                             public DispatchTransport {
    friend class trade::ManagedSession;

    /// \brief Captures the running generation, or zero when unavailable.
    ManagedRuntime();
    /// \brief Revalidates the historical receipt without touching the terminal.
    std::optional<std::uint32_t> receipt_code(const OperationRecord &record) const;
    /// \brief Identifies the observation account in the session's runtime generation.
    AccountKey observation_account() const;
    /// \brief Collects a complete native batch, bracketing the reads with account probes.
    ObservationBatch collect(const ObservationCollectionRequest &request) override;
    /// \brief Runs the barrier and one-shot backend in one critical lane and GIL scope.
    bool with_dispatch(const OperationRecord &checked,
                       const trade::ManagedOpenCapabilitySnapshot &source,
                       const WindowsSingleWriterLease &lease,
                       const std::function<void()> &dispatch);
    /// \brief Available only inside with_dispatch.
    std::optional<AccountKey> current_account() override;
    /// \brief Rejects any record not matching this scope's exact checked operation.
    BackendCallResult submit_once(const OperationRecord &record) override;

    std::uint64_t generation_ = 0;
    _object *module_ = nullptr; ///< Borrowed only for the synchronous dispatch frame.
    const trade::ManagedOpenCapabilitySnapshot *source_ = nullptr; ///< Same lifetime as module_.
    const OperationRecord *checked_ = nullptr;
    std::function<void()> entering_transport_; ///< Internal progress only, never application code.
};

} // namespace mt5bridge::runtime
