#pragma once

/// \file managed_session.hpp
/// \brief Runtime-owned orchestration of a single, isolated managed trade.

#include "private_trade_manager.hpp"
#include "managed_ownership.hpp"
#include "typed_managed_open_request.hpp"
#include <mt5bridge/trade/manager.h>

#include <functional>
#include <map>
#include <memory>

#if defined(MT5BRIDGE_INTERNAL_TESTING)
#define MT5BRIDGE_SESSION_API MT5BRIDGE_EXPORT
#else
#define MT5BRIDGE_SESSION_API
#endif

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

namespace mt5bridge::trade {

/// \brief Outcomes distinguish a durable blocker from a broker refusal or pending evidence.
enum class SessionStatus {
    unavailable = MT5_MANAGER_OFFLINE, idle = MT5_MANAGER_IDLE, prepared = MT5_MANAGER_PREPARED,
    blocked = MT5_MANAGER_BLOCKED, invalid_intent = MT5_MANAGER_INVALID_INTENT,
    recovery_failed = MT5_MANAGER_RECOVERY_FAILED, rejected = MT5_MANAGER_REJECTED,
    reconciling = MT5_MANAGER_RECONCILING, partial = MT5_MANAGER_PARTIAL,
    filled = MT5_MANAGER_FILLED, conflict = MT5_MANAGER_CONFLICT, closed = MT5_MANAGER_CLOSED,
    cancelled = MT5_MANAGER_CANCELLED, dispatching = MT5_MANAGER_DISPATCHING
};

/// \brief Logical quantities use the immutable request's units, not current broker metadata.
struct SessionSnapshot {
    SessionStatus status = SessionStatus::unavailable;
    std::uint64_t trade_id = 0;
    std::uint64_t operation_id = 0;
    std::uint64_t requested = 0;
    std::uint64_t executed = 0;
    std::uint64_t open = 0;
    std::uint64_t pending = 0;
    std::uint32_t retcode = 0;
    bool barrier_reached = false;
    dispatch::ManagedQuantityDomain domain = dispatch::ManagedQuantityDomain::whole_lots;
    OperationKind operation = OperationKind::unspecified;
    std::uint64_t order_ticket = 0;
    std::uint64_t deal_ticket = 0;
    std::uint64_t position_identifier = 0;
    std::uint64_t position_ticket = 0;
    std::optional<SessionStatus> replay_status; ///< Only for a duplicate older than the retained operation.
};

/// \brief Single-owner synchronous core. Only a fresh explicit command can dispatch.
/// \note Recovery and observation can never call the transport.
class ManagedSession final : private ObservationProvider {
public:
    /// \brief Acquires the account lease in the stable shared journal directory.
    MT5BRIDGE_SESSION_API ManagedSession(std::filesystem::path directory, AccountKey account);
    MT5BRIDGE_SESSION_API ~ManagedSession();
    ManagedSession(const ManagedSession &) = delete;
    ManagedSession &operator=(const ManagedSession &) = delete;

    /// \brief Reconstructs from a complete journal scan, without creating a send right.
    MT5BRIDGE_SESSION_API SessionSnapshot recover();
    /// \brief Creates, rechecks and submits at most one typed OPEN.
    MT5BRIDGE_SESSION_API SessionSnapshot open(
        std::uint64_t trade_id, const dispatch::TypedManagedOpenIntent &intent);
    /// \brief Reduces only the proved remainder of the selected trade, in nanolots.
    MT5BRIDGE_SESSION_API SessionSnapshot close(
        std::uint64_t trade_id, std::uint64_t operation_id, std::uint64_t nanolots,
        dispatch::ManagedOpenFilling filling,
        dispatch::ManagedExecution execution = dispatch::ManagedExecution::market,
        std::optional<std::uint32_t> deviation_points = std::nullopt);
    /// \brief Cancels only the live RETURN remainder of the preceding operation.
    MT5BRIDGE_SESSION_API SessionSnapshot cancel(std::uint64_t trade_id, std::uint64_t operation_id);
    /// \brief Runs one observation-only reconciliation step.
    MT5BRIDGE_SESSION_API SessionSnapshot observe();

#if defined(MT5BRIDGE_INTERNAL_TESTING)
    /// \brief Installs a thread-local observer in the DLL's test journal build.
    static MT5BRIDGE_SESSION_API void observe_commits(
        void (*hook)(const OperationRecord &), void (*opening)(const char *));

    /// \brief Test-only boundary between complete preparation and fresh admission.
    std::function<void(WindowsSingleWriterLease &)> after_prepare;

    /// \brief Test history clock only; never used by quote or capability freshness checks.
    std::optional<std::int64_t> history_now_msc;
    /// \brief Test-only boundary after the broker read, before the fenced write.
    std::function<void(WindowsSingleWriterLease &)> after_order_read;
#endif

private:
    friend class ManagedWorker;
    /// \brief Connects the worker queue to the irreversible dispatch edge.
    void observe_dispatch(std::function<void(const SessionSnapshot &)> publish);

    /// \brief Current UTC timestamp for history collection.
    std::int64_t history_now() const;

    /// \brief Veto late executions at the provider boundary, including nested reconciliation reads.
    ObservationBatch collect(const ObservationCollectionRequest &request) override;
    /// \brief Close this reader's clean interval by exact revision CAS, never an inherited one.
    bool release_zero_guard();
    /// \brief Retain the disputed receipt even when another TradeId requested the read.
    void dispute_zero(const OperationRecord &record);

    /// \brief Creates the existing native manager for this operation's history scope.
    bool bind(const managed_trade::ManagedTradeState &state, ObservationWindow window);
    /// \brief Shared factory and unique publication path for OPEN and CLOSE commands.
    SessionSnapshot prepare(const OperationKey &key, const dispatch::TypedManagedOpenIntent &intent,
                            std::optional<dispatch::ManagedPositionTarget> close,
                            std::optional<dispatch::ManagedRemainderTarget> cancel = std::nullopt);
    /// \brief Reconstructs one chronological trade chain without issuing a permit.
    SessionSnapshot restore_trade(const std::vector<OperationRecord> &records,
                                  const OperationRecord *pending = nullptr);
    /// \brief Returns a validated earlier outcome without rolling back the active snapshot.
    SessionSnapshot duplicate(const OperationRecord &prior) const;
    /// \brief Observes RETURN deals even when its REMOVE is unresolved or refused.
    bool reconcile_return_parent();
    /// \brief Reconciles only the bound operation, never re-enters recovery.
    SessionSnapshot observe_current();
    /// \brief Guard the waiting receipt before any account read that could see its first deal.
    bool guard_order_first(const OperationRecord &record);
    /// \brief Persist witnesses before handing an accepted account batch to its original consumer.
    std::optional<ObservationSample> read_history(ObservationCollectionRequest collection,
        const OperationRecord *pending, dispatch::OpeningRead purpose = dispatch::OpeningRead::witnesses_only);
    /// \brief Replace only the observation state of the exact version read by this session.
    bool publish_observation(OperationRecord record, OpeningObservation next);
    /// \brief Rechecks the exact stored tuple and gathers a fresh graph proof.
    SessionSnapshot submit(const OperationRecord &prepared);
    /// \brief Mirrors committed facts without synthesizing sends or broker fills.
    SessionSnapshot snapshot(SessionStatus status);

    AccountKey account_;
    WindowsFileJournalStore store_;
    WindowsSingleWriterLease lease_;
    OperationJournal journal_;
    dispatch::ManagedOwnership ownership_;
    runtime::ManagedRuntime runtime_;
    ObservationCoordinator coordinator_;
    DispatchAdmissionBarrier admission_;
    runtime::OneShotDispatchBackend backend_;
    std::unique_ptr<dispatch::PrivateTradeManager> manager_;
    std::vector<OperationRecord> chain_;
    std::map<std::uint64_t, OperationKey> zeros_; ///< Clean terminal OPEN receipts by broker order.
    std::optional<OperationRecord> zero_guard_; ///< Exact armed revision owned by this uninterrupted reader.
    std::optional<SessionSnapshot> dispute_; ///< An incomplete read or a durable contradiction.
    std::optional<OperationKey> observing_; ///< Only this uninterrupted reader can prove zero.
    bool incomplete_read_ = false; ///< Never clear a read marker after a failed publication.
    SessionSnapshot snapshot_;
};

} // namespace mt5bridge::trade

#undef MT5BRIDGE_SESSION_API
