#pragma once

/// \file managed_ownership.hpp
/// \brief Isolated position evidence derived from B3 opening allocations and the journal.

#include "managed_opening_provenance_producer.hpp"
#include "typed_managed_open_binding.hpp"

#include <mt5bridge/dispatch/file_journal_store.hpp>

namespace mt5bridge::dispatch {

/// \brief A complete order can precede its last deal in the history snapshot.
enum class ManagedOrderEvidence { inconsistent, awaiting_deals, active, filled, cancelled };

/// \brief Requires matching type, symbol, position and exact remaining volume.
ManagedOrderEvidence managed_order_evidence(const OperationRecord &record,
    const ObservationBatch &batch, std::uint64_t position_id, std::uint64_t executed);

/// \brief Before any B3 publication the opening deals must explain the isolated position.
bool isolated_open_evidence(const OperationRecord &record, const ObservationBatch &batch,
                            std::uint64_t position_id, std::uint64_t executed);

/// \brief Historical replay of another trade may only add witnesses, never resolve this order.
enum class OpeningRead { resolve, replay_zero, witnesses_only };

/// \brief Retain attributable deals from the observed interval; only full coverage can prove an outcome.
std::optional<OpeningObservation> observe_opening_order(
    const OperationRecord &record, const ObservationBatch &batch,
    std::int64_t observed_through, OpeningRead purpose = OpeningRead::resolve);

/// \brief Fenced publication and reload in one manager-owned durable namespace.
class ManagedOwnership final {
public:
    /// \brief Uses the existing fact/allocation formats next to the operation journal.
    ManagedOwnership(WindowsFileJournalStore &journal, const WindowsSingleWriterLease &lease);

    /// \brief Publishes the complete entry frontier before the settlement CAS.
    /// \return True only for a current B3D proof covering the exact execution volume.
    bool publish_open(const OperationRecord &record, const ObservationGraph &graph,
                      std::uint64_t executed);

    /// \brief Rejoins a complete allocation and every consumed exit to a fresh account batch.
    /// \return Remaining position or a zero-remaining proof for a fully closed trade.
    std::optional<ManagedPositionTarget> inspect(
        const std::vector<OperationRecord> &records, const ObservationBatch &batch,
        bool historical = false) const;

    /// \brief Proves observed exits before publishing the cumulative settlement.
    std::optional<std::vector<ManagedExitDeal>> prove_exits(
        const OperationRecord &record, const ObservationBatch &batch, std::uint64_t executed) const;

private:
    WindowsFileJournalStore &journal_;
    const WindowsSingleWriterLease &lease_;
    WindowsFileManagedOpeningFactStore facts_;
    WindowsFileManagedOpeningAllocationStore allocations_;
};

} // namespace mt5bridge::dispatch
