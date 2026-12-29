/// \file managed_opening_source_verifier_test.cpp
/// \brief Verifies independent durable OPEN source attribution.

#include "dispatch/managed_opening_source_verifier.hpp"
#include "dispatch/managed_opening_allocation.hpp"
#include "dispatch/managed_opening_provenance_producer.hpp"
#include "dispatch/managed_opening_source_digest.hpp"
#include "dispatch/one_shot_backend.hpp"

#include "support/memory_journal_store.hpp"
#include "support/fake_observation_provider.hpp"

#include <mt5bridge/dispatch/file_journal_store.hpp>
#include <mt5bridge/reconciliation/environment_consistency.hpp>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#endif

namespace {

using namespace mt5bridge;
using namespace mt5bridge::dispatch;

void require(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}

AccountKey account() { return {"demo", 42}; }

OperationKey operation() { return {account(), 71, 9}; }

constexpr ObservationWindow source_window() { return {1000, 2000}; }

class MemoryOpeningFactStore final : public DurableManagedOpeningFactStore {
public:
    ManagedOpeningFactCommitStatus commit(
        const ManagedOpeningDealFact &, const SingleWriterLease &) override {
        return ManagedOpeningFactCommitStatus::io_error;
    }

    ManagedOpeningFactLoadResult load(
        const AccountKey &, std::uint64_t) const override {
        return {ManagedOpeningFactLoadStatus::not_found, std::nullopt};
    }

    ManagedOpeningFactScanResult scan(const AccountKey &) const override {
        return {scan_status, facts};
    }

    ManagedOpeningFactScanStatus scan_status = ManagedOpeningFactScanStatus::complete;
    std::vector<ManagedOpeningDealFact> facts;
};

class MemoryOpeningAllocationStore final : public DurableManagedOpeningAllocationStore {
public:
    ManagedOpeningAllocationCommitStatus prepare(
        const ManagedOpeningAllocationEntry &, const VerifiedManagedOpeningSourceFact &,
        const DurableJournalStore &, const DurableManagedOpeningFactStore &,
        const SingleWriterLease &) override {
        return ManagedOpeningAllocationCommitStatus::io_error;
    }

    ManagedOpeningAllocationPreparationLoadResult load_preparation(
        const ManagedOpeningAllocationKey &) const override {
        return {ManagedOpeningAllocationLoadStatus::not_found, std::nullopt};
    }

    ManagedOpeningAllocationCommitStatus publish(
        const ManagedOpeningAllocationPreparation &, const DurableJournalStore &,
        const DurableManagedOpeningFactStore &, const SingleWriterLease &,
        const ManagedOpeningSourceVerifier &, const ManagedOpeningProvenanceRequest &) override {
        return ManagedOpeningAllocationCommitStatus::io_error;
    }

    ManagedOpeningAllocationLoadResult load(
        const ManagedOpeningAllocationKey &key) const override {
        for (const auto &record : records)
            if (record.key == key)
                return {ManagedOpeningAllocationLoadStatus::found, record};
        return {ManagedOpeningAllocationLoadStatus::not_found, std::nullopt};
    }

    ManagedOpeningAllocationScanResult scan(
        const AccountKey &, const DurableJournalStore &,
        const DurableManagedOpeningFactStore &) const override {
        return {scan_status, records, preparations};
    }

    ManagedOpeningAllocationScanStatus scan_status = ManagedOpeningAllocationScanStatus::complete;
    std::vector<ManagedOpeningAllocationEntry> records;
    std::vector<ManagedOpeningAllocationPreparation> preparations;
};

class TestLease final : public SingleWriterLease {
public:
    std::optional<std::uint64_t> held_fencing_token(
        const AccountKey &candidate) const override {
        if (!held || candidate != account())
            return std::nullopt;
        return token;
    }

    bool with_fencing_capability(
        const AccountKey &candidate, std::uint64_t candidate_token,
        const std::function<void()> &publication) const override {
        if (!held || candidate != account() || candidate_token != token)
            return false;
        ++callback_depth;
        publication();
        if (transfer_after_inner_callback && callback_depth == 2) {
            transfer_after_inner_callback = false;
            ++token;
            ++transfers;
        }
        --callback_depth;
        return true;
    }

    bool held = true;
    mutable std::uint64_t token = 17;
    mutable std::size_t callback_depth = 0;
    mutable bool transfer_after_inner_callback = false;
    mutable std::size_t transfers = 0;
};

class TestAccountProbe final : public runtime::CurrentAccountProbe {
public:
    std::optional<AccountKey> current_account() override { return account(); }
};

class TestTransport final : public runtime::DispatchTransport {
public:
    runtime::BackendCallResult submit_once(const OperationRecord &) override {
        ++calls;
        return {runtime::BackendCallStatus::broker_result,
                runtime::BrokerResultDisposition::accepted, 10009, {0xA0, 0x01},
                {{70, 5001}}};
    }

    std::size_t calls = 0;
};

Mt5DealSnapshot deal(std::uint64_t ticket, double volume,
                     std::uint64_t order_ticket = 3001,
                     std::uint64_t position_identifier = 88001,
                     std::uint32_t type = 0, std::uint32_t entry = 0,
                     std::int64_t time_msc = 1500) {
    Mt5DealSnapshot value{};
    value.ticket = ticket;
    value.order_ticket = order_ticket;
    value.position_id = position_identifier;
    value.type = type;
    value.entry = entry;
    value.volume = volume;
    value.time_msc = time_msc;
    value.known_fields = kManagedOpeningRequiredDealFields;
    return value;
}

// ObservationGraph is deliberately non-movable. Build fixtures through a
// callback so each test still owns the graph for the verifier's lifetime.
template <typename Callback>
void with_graph(const std::vector<Mt5DealSnapshot> &deals, Callback callback) {
    ObservationGraph graph(account());
    ObservationBatch baseline_batch;
    baseline_batch.account = account();
    baseline_batch.observed_domains = ObservationDomain::history_deals;
    baseline_batch.history_deals_window = source_window();
    require(graph.apply(baseline_batch).accepted(),
            "pre-dispatch baseline graph was not accepted");
    const auto baseline = capture_reconciliation_baseline(graph);
    ObservationBatch post_dispatch_batch = baseline_batch;
    post_dispatch_batch.history_deals = deals;
    require(graph.apply(post_dispatch_batch).accepted(),
            "post-dispatch history graph was not accepted");
    callback(graph, baseline);
}

ManagedOpeningDealFact fact_for(const ObservationGraph &graph,
                                std::uint64_t deal_ticket, double volume,
                                std::uint64_t result_source_revision = 2) {
    ManagedOpeningDealObservation observation{
        operation(), result_source_revision, 3001, deal_ticket, 88001,
        kManagedOpeningRequiredDealFields, BrokerPositionDirection::buy,
        BrokerDealEntry::in, 1500, volume, 0.01,
        ManagedOpeningQuantityDomain{2, 1, 1, 1000, 1000},
        graph.domain_revision(ObservationDomain::history_deals),
        graph.instance_id(), graph.domain_revision(ObservationDomain::history_deals),
        source_window().from_msc, source_window().to_msc};
    const ManagedOpeningExecutionRequest request{
        operation(), OperationKind::open, result_source_revision, 3001, 88001};
    const auto result = ManagedOpeningDealFact::from_observation(request, observation);
    require(result.has_value(), "valid source fact was rejected");
    return *result;
}

OperationRecord journal_record(const ReconciliationBaseline &baseline,
                               const std::vector<std::uint64_t> &deal_tickets,
                               std::uint64_t operation_revision = 3,
                               std::uint64_t requested_volume = 0) {
    std::vector<ReconciliationPredicate> predicates;
    std::vector<ReconciliationBinding> bindings;
    std::uint64_t correlation = 70;
    for (std::size_t index = 0; index != deal_tickets.size(); ++index) {
        const auto ticket = deal_tickets[index];
        if (index == 0) {
            // This is the only result-derived anchor that one validated
            // order_send result can produce. Additional fills are discovered
            // by complete DEAL_ORDER history, not fabricated bindings.
            predicates.push_back(expect_reconciliation_transition(
                ReconciliationPredicateKind::history_deal_present, std::nullopt, false,
                ReconciliationTransition::absent_to_present, correlation,
                source_window()));
            bindings.push_back({correlation++, ticket});
        }
    }
    OperationRecord record;
    record.key = operation();
    record.operation_kind = OperationKind::open;
    record.request_payload = {0x01};
    record.result_payload = {0x02};
    record.operation_state = OperationState::accepted;
    record.journal_state = JournalState::result_persisted;
    record.revision = operation_revision;
    record.result_source_revision = operation_revision == 1 ? 1 : operation_revision - 1;
    record.fencing_token = 17;
    record.reconciliation_descriptor = ReconciliationDescriptor{
        account(), baseline, std::move(predicates), OperationState::filled,
        operation().trade_id, operation().operation_id,
        requested_volume != 0 ? requested_volume : (deal_tickets.size() == 2 ? 8U : 5U)};
    record.reconciliation_bindings = std::move(bindings);
    require(record.valid(), "source journal fixture is invalid");
    return record;
}

void accepts_only_independent_source_chain() {
    with_graph({deal(5001, 0.05), deal(5002, 0.03)},
               [](const auto &graph, const auto &baseline) {
        MemoryOpeningFactStore facts;
        facts.facts = {fact_for(graph, 5001, 0.05), fact_for(graph, 5002, 0.03)};
        mt5bridge_test_support::MemoryJournalStore journal;
        auto record = journal_record(baseline, {5001, 5002});
        require(record.reconciliation_bindings.size() == 1 &&
                    record.reconciliation_descriptor &&
                    record.reconciliation_descriptor->predicates.size() == 1 &&
                    record.reconciliation_descriptor->predicates[0].ticket == 0,
                "multiple-fill fixture fabricated a future ticket");
        journal.records.emplace(operation(), std::move(record));
        TestLease lease;
        ManagedOpeningSourceVerifier verifier(
            journal, facts, graph, ManagedOpeningQuantityDomain{2, 1, 1, 1000, 1000}, lease);
        const auto result = verifier.verify(
            {operation(), OperationKind::open, 3, 88001});
        require(result.found(), "independent OPEN source chain was not verified");
        require(result.proof->deal_tickets() == std::vector<std::uint64_t>{5001, 5002},
                "source proof did not retain the canonical deal set");
        require(result.proof->managed_logical_units() == 8,
                "source proof cumulative quantity was not exact");
        require(result.proof->evidence_digest() != 0,
                "source fingerprint was not populated");
    });
}

void rejects_missing_or_rewritten_sources() {
    with_graph({deal(5001, 0.05)}, [](const auto &graph, const auto &baseline) {
        MemoryOpeningFactStore facts;
        mt5bridge_test_support::MemoryJournalStore journal;
        journal.records.emplace(operation(), journal_record(baseline, {5001}));
        TestLease lease;
        ManagedOpeningSourceVerifier verifier(
            journal, facts, graph, ManagedOpeningQuantityDomain{2, 1, 1, 1000, 1000}, lease);
        require(verifier.verify({operation(), OperationKind::open, 3, 88001}).status ==
                    ManagedOpeningSourceVerificationStatus::invalid_evidence,
                "missing durable source fact was accepted");
        facts.facts = {fact_for(graph, 5001, 0.04)};
        require(verifier.verify({operation(), OperationKind::open, 3, 88001}).status ==
                    ManagedOpeningSourceVerificationStatus::invalid_evidence,
                "rewritten broker volume was accepted");
    });
}

void rejects_identity_and_history_contradictions() {
    with_graph({deal(5001, 0.05, 3001, 88002)},
               [](const auto &graph, const auto &baseline) {
        MemoryOpeningFactStore facts;
        facts.facts = {fact_for(graph, 5001, 0.05)};
        mt5bridge_test_support::MemoryJournalStore journal;
        journal.records.emplace(operation(), journal_record(baseline, {5001}));
        TestLease lease;
        ManagedOpeningSourceVerifier verifier(
            journal, facts, graph, ManagedOpeningQuantityDomain{2, 1, 1, 1000, 1000}, lease);
        require(verifier.verify({operation(), OperationKind::open, 3, 88001}).status ==
                    ManagedOpeningSourceVerificationStatus::invalid_evidence,
                "foreign position execution was accepted");
        auto request = ManagedOpeningProvenanceRequest{
            operation(), OperationKind::open, 4, 88002};
        require(verifier.verify(request).status ==
                    ManagedOpeningSourceVerificationStatus::invalid_evidence,
                "stale journal revision was accepted");
    });
    with_graph({deal(5001, 0.05), deal(5002, 0.01, 3999, 88001)},
               [](const auto &graph, const auto &baseline) {
                   MemoryOpeningFactStore facts;
                   facts.facts = {fact_for(graph, 5001, 0.05)};
                   mt5bridge_test_support::MemoryJournalStore journal;
                   journal.records.emplace(operation(), journal_record(baseline, {5001}));
                   TestLease lease;
                   ManagedOpeningSourceVerifier verifier(
                       journal, facts, graph,
                       ManagedOpeningQuantityDomain{2, 1, 1, 1000, 1000}, lease);
                   require(verifier.verify({operation(), OperationKind::open, 3, 88001})
                                   .status ==
                               ManagedOpeningSourceVerificationStatus::invalid_evidence,
                           "external same-position execution was accepted");
               });
    {
        ObservationGraph graph(account());
        ObservationBatch baseline_batch;
        baseline_batch.account = account();
        baseline_batch.observed_domains = ObservationDomain::history_deals;
        baseline_batch.history_deals_window = source_window();
        require(graph.apply(baseline_batch).accepted(),
                "multiple-position baseline fixture was rejected");
        const auto baseline = capture_reconciliation_baseline(graph);
        ObservationBatch batch;
        batch.account = account();
        batch.observed_domains = ObservationDomain::positions |
                                 ObservationDomain::history_deals;
        batch.position_history_order = PositionHistoryOrder::positions_before_history_deals;
        batch.history_deals_window = source_window();
        batch.history_deals = {deal(5001, 0.05)};
        Mt5PositionSnapshot first{};
        first.ticket = 7001;
        first.identifier = 88001;
        first.known_fields = MT5BRIDGE_POSITION_KNOWN_TICKET |
                             MT5BRIDGE_POSITION_KNOWN_IDENTIFIER;
        auto second = first;
        second.ticket = 7002;
        batch.positions = {first, second};
        require(graph.apply(batch).accepted(), "multiple-position fixture was rejected");
        MemoryOpeningFactStore facts;
        facts.facts = {fact_for(graph, 5001, 0.05)};
        mt5bridge_test_support::MemoryJournalStore journal;
        journal.records.emplace(operation(), journal_record(baseline, {5001}));
        TestLease lease;
        ManagedOpeningSourceVerifier verifier(
            journal, facts, graph, ManagedOpeningQuantityDomain{2, 1, 1, 1000, 1000}, lease);
        require(verifier.verify({operation(), OperationKind::open, 3, 88001}).status ==
                    ManagedOpeningSourceVerificationStatus::invalid_evidence,
                "multiple positions for one identifier were accepted");
    }
}

void survives_graph_restart_but_not_lease_revocation() {
    MemoryOpeningFactStore facts;
    mt5bridge_test_support::MemoryJournalStore journal;
    TestLease lease;
    std::vector<ManagedOpeningDealFact> retained;
    with_graph({deal(5001, 0.05)}, [&](const auto &graph, const auto &baseline) {
        retained.push_back(fact_for(graph, 5001, 0.05));
        journal.records.emplace(operation(), journal_record(baseline, {5001}));
    });
    with_graph({deal(5001, 0.05)}, [&](const auto &restarted_graph, const auto &) {
        facts.facts = retained;
        ManagedOpeningSourceVerifier verifier(
            journal, facts, restarted_graph,
            ManagedOpeningQuantityDomain{2, 1, 1, 1000, 1000}, lease);
        const auto restarted_result =
            verifier.verify({operation(), OperationKind::open, 3, 88001});
        require(restarted_result.found(),
                "durable source proof did not survive graph restart re-observation");
        lease.held = false;
        require(verifier.verify({operation(), OperationKind::open, 3, 88001}).status ==
                    ManagedOpeningSourceVerificationStatus::lease_not_held,
                "revoked fencing capability was accepted");
    });
}

void accepts_idempotent_repoll_without_rewriting_receipt() {
    ObservationGraph graph(account());
    ObservationBatch baseline_batch;
    baseline_batch.account = account();
    baseline_batch.observed_domains = ObservationDomain::history_deals;
    baseline_batch.history_deals_window = source_window();
    require(graph.apply(baseline_batch).accepted(), "repoll baseline was rejected");
    const auto baseline = capture_reconciliation_baseline(graph);
    ObservationBatch post_dispatch = baseline_batch;
    post_dispatch.history_deals = {deal(5001, 0.05)};
    require(graph.apply(post_dispatch).accepted(), "repoll history was rejected");

    MemoryOpeningFactStore facts;
    facts.facts = {fact_for(graph, 5001, 0.05)};
    const auto original_receipt = facts.facts.front().admission_receipt();
    mt5bridge_test_support::MemoryJournalStore journal;
    journal.records.emplace(operation(), journal_record(baseline, {5001}));
    TestLease lease;
    ManagedOpeningSourceVerifier verifier(
        journal, facts, graph, ManagedOpeningQuantityDomain{2, 1, 1, 1000, 1000}, lease);
    require(verifier.verify({operation(), OperationKind::open, 3, 88001}).found(),
            "first complete poll was not admitted");

    // The same deal observed again gets a newer graph evidence revision. The
    // durable B3A receipt remains the first admission and must not be replaced.
    require(graph.apply(post_dispatch).accepted(), "repoll refresh was rejected");
    require(verifier.verify({operation(), OperationKind::open, 3, 88001}).found(),
            "unchanged complete repoll invalidated source proof");
    require(facts.facts.front().admission_receipt() == original_receipt,
            "repoll changed the immutable admission receipt");

    ObservationBatch unrelated = baseline_batch;
    unrelated.history_deals_window = ObservationWindow{2100, 2200};
    require(graph.apply(unrelated).accepted(), "unrelated history poll was rejected");
    require(verifier.verify({operation(), OperationKind::open, 3, 88001}).found(),
            "non-overlapping complete poll invalidated source proof");
}

void rejects_newer_complete_history_contradictions() {
    const auto run = [](ObservationWindow contradiction_window,
                        std::vector<Mt5DealSnapshot> contradiction_deals,
                        const char *message) {
        ObservationGraph graph(account());
        ObservationBatch baseline_batch;
        baseline_batch.account = account();
        baseline_batch.observed_domains = ObservationDomain::history_deals;
        baseline_batch.history_deals_window = source_window();
        require(graph.apply(baseline_batch).accepted(),
                "contradiction baseline was rejected");
        const auto baseline = capture_reconciliation_baseline(graph);
        ObservationBatch observed = baseline_batch;
        observed.history_deals = {deal(5001, 0.05)};
        require(graph.apply(observed).accepted(),
                "contradiction source sample was rejected");

        MemoryOpeningFactStore facts;
        facts.facts = {fact_for(graph, 5001, 0.05)};
        mt5bridge_test_support::MemoryJournalStore journal;
        journal.records.emplace(operation(), journal_record(baseline, {5001}));
        TestLease lease;
        ManagedOpeningSourceVerifier verifier(
            journal, facts, graph,
            ManagedOpeningQuantityDomain{2, 1, 1, 1000, 1000}, lease);
        require(verifier.verify({operation(), OperationKind::open, 3, 88001}).found(),
                "contradiction source fixture was not initially admitted");

        ObservationBatch contradiction = baseline_batch;
        contradiction.history_deals_window = contradiction_window;
        contradiction.history_deals = std::move(contradiction_deals);
        require(graph.apply(contradiction).accepted(),
                "newer contradiction sample was rejected by the graph");
        require(verifier.verify({operation(), OperationKind::open, 3, 88001}).status ==
                    ManagedOpeningSourceVerificationStatus::invalid_evidence,
                message);
    };

    run(source_window(), {},
        "deal missing from a newer complete history sample was accepted");
    run(ObservationWindow{1400, 1600}, {},
        "deal missing from a newer narrow covering sample was accepted");
    run(source_window(), {deal(5001, 0.04)},
        "rewritten deal in a newer complete history sample was accepted");
}

void accepts_later_partial_fill_at_stable_source_revision() {
    ObservationGraph graph(account());
    ObservationBatch baseline_batch;
    baseline_batch.account = account();
    baseline_batch.observed_domains = ObservationDomain::history_deals;
    baseline_batch.history_deals_window = source_window();
    require(graph.apply(baseline_batch).accepted(),
            "later-fill baseline was rejected");
    const auto baseline = capture_reconciliation_baseline(graph);

    ObservationBatch first_fill = baseline_batch;
    first_fill.history_deals = {deal(5001, 0.05)};
    require(graph.apply(first_fill).accepted(), "first fill was rejected");
    const auto retained_first = fact_for(graph, 5001, 0.05);

    ObservationBatch second_fill = baseline_batch;
    second_fill.history_deals = {deal(5001, 0.05), deal(5002, 0.03)};
    require(graph.apply(second_fill).accepted(), "second fill was rejected");
    MemoryOpeningFactStore facts;
    facts.facts = {retained_first, fact_for(graph, 5002, 0.03)};
    require(facts.facts.front().admission_receipt().source_revision <
                facts.facts.back().admission_receipt().source_revision,
            "later fill did not retain a later admission receipt");

    mt5bridge_test_support::MemoryJournalStore journal;
    auto record = journal_record(baseline, {5001, 5002});
    record.operation_state = OperationState::reconciling;
    ++record.revision;
    require(record.valid() && record.result_source_revision == 2,
            "later-fill journal fixture is invalid");
    // Both immutable facts identify the same broker-result source revision;
    // the first receipt is not rewritten by the later poll or lifecycle step.
    journal.records.emplace(operation(), record);
    TestLease lease;
    ManagedOpeningSourceVerifier verifier(
        journal, facts, graph,
        ManagedOpeningQuantityDomain{2, 1, 1, 1000, 1000}, lease);
    const auto result = verifier.verify({operation(), OperationKind::open, 4, 88001});
    require(result.found() &&
                result.proof->operation_revision() == record.result_source_revision,
            "later partial fill required rewriting the immutable source revision");
}

void rejects_fabricated_graph_recovery() {
    static_assert(!std::is_constructible_v<ObservationGraph, AccountKey, std::uint64_t>,
                  "a caller must not select the identity of a new graph");
    static_assert(!std::is_copy_constructible_v<ObservationGraph>,
                  "copying a graph must not duplicate its identity");
    MemoryOpeningFactStore facts;
    mt5bridge_test_support::MemoryJournalStore journal;
    TestLease lease;
    with_graph({deal(5001, 0.05)}, [&](const auto &graph, const auto &baseline) {
        facts.facts = {fact_for(graph, 5001, 0.05)};
        journal.records.emplace(operation(), journal_record(baseline, {5001, 5002}));
        ObservationGraph simultaneous(account());
        require(simultaneous.instance_id() != graph.instance_id(),
                "two live graphs acquired the same identity");
    });

    const auto retained = facts.facts;
    ObservationBatch current;
    current.account = account();
    current.observed_domains = ObservationDomain::history_deals;
    current.history_deals_window = source_window();
    current.history_deals = {deal(5001, 0.05)};
    ObservationGraph restarted(account());
    ManagedOpeningSourceVerifier verifier(
        journal, facts, restarted, ManagedOpeningQuantityDomain{2, 1, 1, 1000, 1000}, lease);
    const ManagedOpeningProvenanceRequest request{operation(), OperationKind::open, 3, 88001};
    require(!verifier.verify(request).found(), "empty restart graph produced source proof");
    // The broker supplies only current history, never the old empty baseline.
    require(restarted.apply(current).accepted(), "current history was rejected");
    require(restarted.revision() == 1 && verifier.verify(request).found(),
            "current full history did not recheck the durable original fact");
    facts.facts.clear();
    require(!verifier.verify(request).found(), "current history alone manufactured a receipt");
    facts.facts = retained;
    current.history_deals.push_back(deal(5002, 0.03));
    require(restarted.apply(current).accepted(), "late current fill was rejected by graph");
    facts.facts.push_back(fact_for(restarted, 5002, 0.03));
    const auto extended = verifier.verify(request);
    require(extended.found() &&
                extended.proof->deal_tickets() == std::vector<std::uint64_t>{5001, 5002},
            "bounded cross-instance late fill was not verified");

    // A graph with only the late ticket cannot establish the immutable older
    // frontier, regardless of how its local revisions are padded.
    ObservationGraph incomplete(account());
    ObservationBatch only_late = current;
    only_late.history_deals = {deal(5002, 0.03)};
    require(incomplete.apply(only_late).accepted(), "incomplete current history failed");
    facts.facts = retained;
    facts.facts.push_back(fact_for(incomplete, 5002, 0.03));
    ManagedOpeningSourceVerifier incomplete_verifier(
        journal, facts, incomplete,
        ManagedOpeningQuantityDomain{2, 1, 1, 1000, 1000}, lease);
    require(!incomplete_verifier.verify(request).found(),
            "missing historical ticket acquired cross-instance authority");
}

void accepts_production_reachable_one_shot_result() {
    using mt5bridge_test_support::FakeObservationProvider;
    ObservationBatch baseline_batch;
    baseline_batch.account = account();
    baseline_batch.observed_domains = ObservationDomain::active_orders |
                                      ObservationDomain::positions |
                                      ObservationDomain::history_orders |
                                      ObservationDomain::history_deals;
    baseline_batch.history_orders_window = source_window();
    baseline_batch.history_deals_window = source_window();
    baseline_batch.position_history_order =
        PositionHistoryOrder::positions_before_history_deals;
    Mt5PositionSnapshot position{};
    position.ticket = 7001;
    position.identifier = 88001;
    position.type = 0;
    position.known_fields = MT5BRIDGE_POSITION_KNOWN_TICKET |
                            MT5BRIDGE_POSITION_KNOWN_IDENTIFIER |
                            MT5BRIDGE_POSITION_KNOWN_TYPE;
    baseline_batch.positions = {position};
    Mt5HistoryOrderSnapshot history_order{};
    history_order.ticket = 3001;
    history_order.position_id = 88001;
    history_order.time_done_msc = 1500;
    history_order.known_fields = MT5BRIDGE_ORDER_KNOWN_TICKET |
                                 MT5BRIDGE_ORDER_KNOWN_POSITION_ID |
                                 MT5BRIDGE_ORDER_KNOWN_TIME_DONE;
    baseline_batch.history_orders = {history_order};
    ObservationBatch post_dispatch = baseline_batch;
    post_dispatch.history_deals = {deal(5001, 0.05)};
    FakeObservationProvider provider(
        {baseline_batch, baseline_batch, baseline_batch, post_dispatch});
    ObservationCoordinator coordinator(provider, account());
    ObservationCollectionRequest collection;
    collection.history_deals_window = source_window();
    collection.history_orders_window = source_window();
    collection.position_history_order = PositionHistoryOrder::positions_before_history_deals;
    const auto baseline_sample = coordinator.refresh(collection);
    require(baseline_sample.sample.has_value(), "production baseline observation failed");
    const auto first = coordinator.refresh(collection);
    const auto second = coordinator.refresh(collection);
    require(first.sample && second.sample, "production history observations failed");
    EnvironmentConsistencyRequest consistency_request;
    consistency_request.history_deals_window = source_window();
    consistency_request.history_orders_window = source_window();
    const auto consistency = EnvironmentConsistencyPolicy::evaluate(
        {*first.sample, *second.sample}, consistency_request);
    require(consistency.consistent() && consistency.proof,
            "production consistency proof was not admitted");
    const auto baseline = coordinator.capture_baseline();

    const auto descriptor = ReconciliationDescriptor{
        account(), baseline,
        {expect_reconciliation_transition(
            ReconciliationPredicateKind::history_deal_present, std::nullopt, false,
            ReconciliationTransition::absent_to_present, 70, source_window())},
        OperationState::filled, operation().trade_id, operation().operation_id, 5};
    mt5bridge_test_support::MemoryJournalStore journal_store;
    OperationJournal journal(journal_store);
    require(journal.create(operation(), {0x01}, OperationKind::open).accepted(),
            "production journal create failed");
    require(journal.transition_operation(operation(), OperationState::prechecking).accepted(),
            "production prechecking failed");
    require(journal.transition_journal(operation(), JournalState::prechecked).accepted(),
            "production prechecked failed");
    require(journal.transition_journal(operation(), JournalState::dispatch_intent_persisted)
                .accepted(),
            "production dispatch-intent transition failed");
    require(journal.persist_reconciliation_descriptor(operation(), descriptor).accepted(),
            "production descriptor persistence failed");
    TestLease lease;
    DispatchAdmissionBarrier admission(journal, coordinator.graph(),
                                       EnvironmentConsistencyRequest{});
    DispatchAdmissionRequest admission_request;
    admission_request.current_account = account();
    admission_request.environment_proof = consistency.proof;
    auto admitted = admission.admit(operation(), admission_request, lease);
    require(admitted.admitted(), "production dispatch barrier did not admit");
    runtime::OneShotDispatchBackend backend;
    TestTransport transport;
    TestAccountProbe account_probe;
    const auto executed = backend.execute(journal, operation(), std::move(*admitted.permit),
                                          account_probe, lease, transport);
    require(executed.completed() && executed.record && transport.calls == 1,
            "production one-shot dispatch did not complete");
    require(executed.record->journal_state == JournalState::result_persisted &&
                executed.record->operation_state == OperationState::accepted &&
                executed.record->result_source_revision != 0,
                "result-source anchor was not retained across lifecycle transition");

    const auto post_dispatch_sample = coordinator.refresh(collection);
    require(post_dispatch_sample.sample.has_value(),
            "production post-dispatch history observation failed");

    MemoryOpeningFactStore facts;
    facts.facts = {fact_for(coordinator.graph(), 5001, 0.05,
                           executed.record->result_source_revision)};
    ManagedOpeningSourceVerifier verifier(
        journal_store, facts, coordinator.graph(),
        ManagedOpeningQuantityDomain{2, 1, 1, 1000, 1000}, lease);
    const auto accepted = verifier.verify(
        {operation(), OperationKind::open, executed.record->revision, 88001});
    require(accepted.found() &&
                accepted.proof->operation_revision() ==
                    executed.record->result_source_revision,
            "production-reachable result did not pass source verifier");

    const auto reconciling =
        journal.transition_operation(operation(), OperationState::reconciling);
    require(reconciling.accepted() && reconciling.record &&
                reconciling.record->result_source_revision ==
                    executed.record->result_source_revision,
            "accepted result did not retain its source across reconciliation");
    const auto after_transition = verifier.verify(
        {operation(), OperationKind::open, reconciling.record->revision, 88001});
    require(after_transition.found() &&
                after_transition.proof->operation_revision() ==
                    accepted.proof->operation_revision() &&
                after_transition.proof->evidence_digest() ==
                    accepted.proof->evidence_digest(),
            "lifecycle transition changed immutable OPEN source identity");
}

void rejects_invalid_requests_and_store_failures() {
    with_graph({deal(5001, 0.05)}, [](const auto &graph, const auto &baseline) {
        MemoryOpeningFactStore facts;
        facts.facts = {fact_for(graph, 5001, 0.05)};
        mt5bridge_test_support::MemoryJournalStore journal;
        journal.records.emplace(operation(), journal_record(baseline, {5001}));
        TestLease lease;
        ManagedOpeningSourceVerifier verifier(
            journal, facts, graph, ManagedOpeningQuantityDomain{2, 1, 1, 1000, 1000}, lease);
        auto invalid = ManagedOpeningProvenanceRequest{operation(), OperationKind::close, 3,
                                                       88001};
        require(verifier.verify(invalid).status ==
                    ManagedOpeningSourceVerificationStatus::invalid_request,
                "non-OPEN query was accepted");
        facts.scan_status = ManagedOpeningFactScanStatus::io_error;
        require(verifier.verify({operation(), OperationKind::open, 3, 88001}).status ==
                    ManagedOpeningSourceVerificationStatus::io_error,
                "fact-store I/O failure was hidden");
    });
    with_graph({deal(5001, 0.05)}, [](const auto &graph, const auto &baseline) {
        MemoryOpeningFactStore facts;
        facts.facts = {fact_for(graph, 5001, 0.05)};
        mt5bridge_test_support::MemoryJournalStore journal;
        auto record = journal_record(baseline, {5001});
        record.reconciliation_descriptor->predicates.front().ticket = 5001;
        record.reconciliation_bindings.clear();
        require(record.valid(), "known-ticket journal fixture is invalid");
        journal.records.emplace(operation(), std::move(record));
        TestLease lease;
        ManagedOpeningSourceVerifier verifier(
            journal, facts, graph, ManagedOpeningQuantityDomain{2, 1, 1, 1000, 1000}, lease);
        require(verifier.verify({operation(), OperationKind::open, 3, 88001}).status ==
                    ManagedOpeningSourceVerificationStatus::invalid_evidence,
                "caller-known history ticket was treated as result authority");
    });
    with_graph({deal(5001, 0.05)}, [](const auto &graph, const auto &baseline) {
        MemoryOpeningFactStore facts;
        facts.facts = {fact_for(graph, 5001, 0.05)};
        mt5bridge_test_support::MemoryJournalStore journal;
        auto record = journal_record(baseline, {5001});
        record.reconciliation_descriptor->predicates.push_back(
            expect_reconciliation_transition(
                ReconciliationPredicateKind::history_deal_present, 5002, false,
                ReconciliationTransition::absent_to_present, 0, source_window()));
        require(record.valid(), "fabricated future-ticket fixture is invalid");
        journal.records.emplace(operation(), std::move(record));
        TestLease lease;
        ManagedOpeningSourceVerifier verifier(
            journal, facts, graph, ManagedOpeningQuantityDomain{2, 1, 1, 1000, 1000}, lease);
        require(verifier.verify({operation(), OperationKind::open, 3, 88001}).status ==
                    ManagedOpeningSourceVerificationStatus::invalid_evidence,
                "fabricated future history ticket was accepted");
    });
}

void rejects_non_causal_or_stale_history_evidence() {
    // The deal was already present in the graph when the durable baseline was
    // captured. A later verifier call cannot turn that into absent_to_present.
    ObservationGraph preexisting_graph(account());
    ObservationBatch existing;
    existing.account = account();
    existing.observed_domains = ObservationDomain::history_deals;
    existing.history_deals_window = source_window();
    existing.history_deals = {deal(5001, 0.05)};
    require(preexisting_graph.apply(existing).accepted(),
            "preexisting-deal fixture was rejected");
    const auto baseline = capture_reconciliation_baseline(preexisting_graph);
    MemoryOpeningFactStore facts;
    facts.facts = {fact_for(preexisting_graph, 5001, 0.05)};
    mt5bridge_test_support::MemoryJournalStore journal;
    journal.records.emplace(operation(), journal_record(baseline, {5001}));
    TestLease lease;
    ManagedOpeningSourceVerifier verifier(
        journal, facts, preexisting_graph,
        ManagedOpeningQuantityDomain{2, 1, 1, 1000, 1000}, lease);
    require(verifier.verify({operation(), OperationKind::open, 3, 88001}).status ==
                ManagedOpeningSourceVerificationStatus::invalid_evidence,
            "deal existing before baseline was accepted");
    require(preexisting_graph.apply(existing).accepted(),
            "preexisting-deal repoll was rejected");
    facts.facts = {fact_for(preexisting_graph, 5001, 0.05)};
    require(verifier.verify({operation(), OperationKind::open, 3, 88001}).status ==
                ManagedOpeningSourceVerificationStatus::invalid_evidence,
            "repoll of a preexisting deal was accepted as a new admission");

    // A later deal batch without a complete window must not inherit an old
    // complete-window coverage entry.
    ObservationGraph stale_coverage_graph(account());
    require(stale_coverage_graph.apply(existing).accepted(),
            "stale coverage baseline was rejected");
    const auto stale_baseline = capture_reconciliation_baseline(stale_coverage_graph);
    ObservationBatch uncovered = existing;
    uncovered.history_deals = {deal(5001, 0.05)};
    uncovered.history_deals_window.reset();
    require(stale_coverage_graph.apply(uncovered).accepted(),
            "uncovered deal batch was rejected");
    MemoryOpeningFactStore stale_facts;
    stale_facts.facts = {fact_for(stale_coverage_graph, 5001, 0.05)};
    mt5bridge_test_support::MemoryJournalStore stale_journal;
    stale_journal.records.emplace(operation(), journal_record(stale_baseline, {5001}));
    ManagedOpeningSourceVerifier stale_verifier(
        stale_journal, stale_facts, stale_coverage_graph,
        ManagedOpeningQuantityDomain{2, 1, 1, 1000, 1000}, lease);
    require(stale_verifier.verify({operation(), OperationKind::open, 3, 88001}).status ==
                ManagedOpeningSourceVerificationStatus::invalid_evidence,
            "old complete coverage authorized an uncovered deal");
}

void rejects_unreconstructable_lifecycle_and_volume_states() {
    with_graph({deal(5001, 0.05)}, [](const auto &graph, const auto &baseline) {
        MemoryOpeningFactStore facts;
        facts.facts = {fact_for(graph, 5001, 0.05)};
        mt5bridge_test_support::MemoryJournalStore journal;
        auto record = journal_record(baseline, {5001});
        auto legacy = record;
        legacy.result_source_revision = 0;
        require(legacy.valid(), "legacy source-anchor fixture is invalid");
        journal.records.emplace(operation(), legacy);
        TestLease lease;
        ManagedOpeningSourceVerifier verifier(
            journal, facts, graph, ManagedOpeningQuantityDomain{2, 1, 1, 1000, 1000}, lease);
        require(verifier.verify({operation(), OperationKind::open, 3, 88001}).status ==
                    ManagedOpeningSourceVerificationStatus::invalid_evidence,
                "legacy journal without a source anchor produced a proof");

        record.reconciliation_descriptor->requested_volume = 4;
        require(record.valid(), "under-requested volume fixture is invalid");
        journal.records[operation()] = record;
        require(verifier.verify({operation(), OperationKind::open, 3, 88001}).status ==
                    ManagedOpeningSourceVerificationStatus::invalid_evidence,
                "managed volume above requested quantity was accepted");

        record.reconciliation_descriptor->requested_volume = 5;
        record.journal_state = JournalState::reconciling;
        record.operation_state = OperationState::reconciling;
        record.revision = 4;
        require(record.valid(), "lifecycle revision fixture is invalid");
        journal.records[operation()] = record;
        require(verifier.verify({operation(), OperationKind::open, 4, 88001}).status ==
                    ManagedOpeningSourceVerificationStatus::invalid_evidence,
                "latest lifecycle revision was treated as immutable source anchor");
    });
}

#if defined(_WIN32)
int cross_process_recovery_child(const std::filesystem::path &root) {
    try {
        WindowsFileJournalStore journal(root / "journal");
        WindowsFileManagedOpeningFactStore facts(root / "facts");
        WindowsFileManagedOpeningAllocationStore allocations(root / "allocations");
        WindowsSingleWriterLease lease(root / "lease", account());
        require(journal.ready() && facts.ready() && allocations.ready() && lease.ready(),
                "cross-process child stores did not open");

        ObservationGraph graph(account());
        ObservationBatch current;
        current.account = account();
        current.observed_domains = ObservationDomain::history_deals;
        current.history_deals_window = source_window();
        current.history_deals = {deal(5001, 0.05), deal(5002, 0.03)};
        require(graph.apply(current).accepted(), "cross-process child history failed");
        const auto new_fact = fact_for(graph, 5002, 0.03, 1);
        require(facts.commit(new_fact, lease) == ManagedOpeningFactCommitStatus::committed,
                "cross-process child fact was not committed");

        ManagedOpeningSourceVerifier verifier(
            journal, facts, graph, ManagedOpeningQuantityDomain{2, 1, 1, 1000, 1000}, lease);
        ManagedOpeningAllocationPublisher publisher(
            verifier, facts, allocations, journal, lease);
        const ManagedOpeningProvenanceRequest request{
            operation(), OperationKind::open, 1, 88001};
        const auto proof = verifier.verify(request);
        require(proof.found() &&
                    proof.proof->deal_tickets() ==
                        std::vector<std::uint64_t>{5001, 5002},
                "cross-process child did not verify the cumulative source");
        const auto prepared = publisher.prepare(request);
        require(prepared.status == ManagedOpeningAllocationPublicationStatus::prepared &&
                    prepared.record,
                "cross-process child did not prepare the successor");
        require(publisher.publish(prepared.record->key, request).status ==
                    ManagedOpeningAllocationPublicationStatus::published,
                "cross-process child did not publish the successor");
        std::ofstream identity(root / "child-graph-id.txt", std::ios::trunc);
        require(static_cast<bool>(identity), "cross-process child identity file could not open");
        identity << graph.instance_id() << '\n';
        identity.flush();
        require(static_cast<bool>(identity), "cross-process child identity was not durable");
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

std::uint64_t run_cross_process_recovery(
    const std::string &executable, const std::filesystem::path &root) {
    const auto executable_path = std::filesystem::path(executable).wstring();
    const auto root_path = root.wstring();
    const wchar_t *arguments[] = {
        executable_path.c_str(), L"--cross-process-recovery", root_path.c_str(), nullptr};
    const auto status = _wspawnv(_P_WAIT, executable_path.c_str(), arguments);
    require(status == 0, "cross-process child failed");
    std::ifstream identity(root / "child-graph-id.txt");
    require(static_cast<bool>(identity), "cross-process child returned no graph identity");
    std::uint64_t graph_id = 0;
    identity >> graph_id;
    require(identity && graph_id != 0, "cross-process child graph identity was invalid");
    return graph_id;
}

void accepts_two_process_cross_instance_recovery(const std::string &executable) {
    const auto root = std::filesystem::temp_directory_path() /
                      "mt5bridge-b3c-cross-process";
    std::error_code cleanup_error;
    std::filesystem::remove_all(root, cleanup_error);
    std::uint64_t original_graph_id = 0;
    ManagedOpeningAllocationEntry original_entry;
    try {
        {
            ObservationGraph original(account());
            original_graph_id = original.instance_id();
            ObservationBatch history;
            history.account = account();
            history.observed_domains = ObservationDomain::history_deals;
            history.history_deals_window = source_window();
            require(original.apply(history).accepted(), "cross-process baseline failed");
            const auto baseline = capture_reconciliation_baseline(original);
            history.history_deals = {deal(5001, 0.05)};
            require(original.apply(history).accepted(), "cross-process first fill failed");

            WindowsFileJournalStore journal(root / "journal");
            WindowsFileManagedOpeningFactStore facts(root / "facts");
            WindowsFileManagedOpeningAllocationStore allocations(root / "allocations");
            WindowsSingleWriterLease lease(root / "lease", account());
            require(journal.ready() && facts.ready() && allocations.ready() && lease.ready(),
                    "cross-process parent stores did not open");
            auto record = journal_record(baseline, {5001}, 1, 8);
            const auto token = lease.held_fencing_token(account());
            require(token.has_value(), "cross-process parent lease failed");
            record.fencing_token = *token;
            const auto journal_status = journal.commit(record, std::nullopt);
            const auto fact_status = facts.commit(fact_for(original, 5001, 0.05, 1), lease);
            require(journal_status == StoreCommitStatus::committed &&
                        fact_status == ManagedOpeningFactCommitStatus::committed,
                    "cross-process parent sources were not durable");
            ManagedOpeningSourceVerifier verifier(
                journal, facts, original,
                ManagedOpeningQuantityDomain{2, 1, 1, 1000, 1000}, lease);
            ManagedOpeningAllocationPublisher publisher(
                verifier, facts, allocations, journal, lease);
            const ManagedOpeningProvenanceRequest request{
                operation(), OperationKind::open, 1, 88001};
            const auto prepared = publisher.prepare(request);
            require(prepared.status == ManagedOpeningAllocationPublicationStatus::prepared &&
                        prepared.record,
                    "cross-process parent did not prepare the original");
            original_entry = *prepared.record;
            require(publisher.publish(original_entry.key, request).status ==
                        ManagedOpeningAllocationPublicationStatus::published,
                    "cross-process parent did not publish the original");
        }

        const auto child_graph_id = run_cross_process_recovery(executable, root);
        require(child_graph_id != 0 && child_graph_id != original_graph_id,
                "independent processes reused an observation graph identity");

        WindowsFileJournalStore journal(root / "journal");
        WindowsFileManagedOpeningFactStore facts(root / "facts");
        WindowsFileManagedOpeningAllocationStore allocations(root / "allocations");
        require(journal.ready() && facts.ready() && allocations.ready(),
                "cross-process verification stores did not reopen");
        const auto recovered = allocations.scan(account(), journal, facts);
        require(recovered.complete() && recovered.records.size() == 2 &&
                    recovered.preparations.empty(),
                "cross-process recovery did not retain both immutable frontiers");
        const auto unchanged = allocations.load(original_entry.key);
        require(unchanged.found() && *unchanged.record == original_entry,
                "cross-process recovery rewrote the original frontier");
    } catch (...) {
        std::filesystem::remove_all(root, cleanup_error);
        throw;
    }
    std::filesystem::remove_all(root, cleanup_error);
}

void accepts_production_reachable_filesystem_allocation() {
    using mt5bridge_test_support::FakeObservationProvider;
    const auto root = std::filesystem::temp_directory_path() /
                      "mt5bridge-b3c-production-reachable";
    std::error_code cleanup_error;
    std::filesystem::remove_all(root, cleanup_error);
    try {
        {
            ObservationBatch baseline_batch;
            baseline_batch.account = account();
            baseline_batch.observed_domains = ObservationDomain::active_orders |
                                              ObservationDomain::positions |
                                              ObservationDomain::history_orders |
                                              ObservationDomain::history_deals;
            baseline_batch.history_orders_window = source_window();
            baseline_batch.history_deals_window = source_window();
            baseline_batch.position_history_order =
                PositionHistoryOrder::positions_before_history_deals;
            Mt5PositionSnapshot position{};
            position.ticket = 7001;
            position.identifier = 88001;
            position.type = 0;
            position.known_fields = MT5BRIDGE_POSITION_KNOWN_TICKET |
                                    MT5BRIDGE_POSITION_KNOWN_IDENTIFIER |
                                    MT5BRIDGE_POSITION_KNOWN_TYPE;
            baseline_batch.positions = {position};
            Mt5HistoryOrderSnapshot history_order{};
            history_order.ticket = 3001;
            history_order.position_id = 88001;
            history_order.time_done_msc = 1500;
            history_order.known_fields = MT5BRIDGE_ORDER_KNOWN_TICKET |
                                         MT5BRIDGE_ORDER_KNOWN_POSITION_ID |
                                         MT5BRIDGE_ORDER_KNOWN_TIME_DONE;
            baseline_batch.history_orders = {history_order};
            ObservationBatch post_dispatch = baseline_batch;
            post_dispatch.history_deals = {deal(5001, 0.05)};
            FakeObservationProvider provider(
                {baseline_batch, baseline_batch, baseline_batch, post_dispatch});
            ObservationCoordinator coordinator(provider, account());
            ObservationCollectionRequest collection;
            collection.history_deals_window = source_window();
            collection.history_orders_window = source_window();
            collection.position_history_order = PositionHistoryOrder::positions_before_history_deals;
            require(coordinator.refresh(collection).sample.has_value(),
                    "production filesystem baseline observation failed");
            const auto first = coordinator.refresh(collection);
            const auto second = coordinator.refresh(collection);
            require(first.sample && second.sample,
                    "production filesystem consistency observations failed");
            EnvironmentConsistencyRequest consistency_request;
            consistency_request.history_deals_window = source_window();
            consistency_request.history_orders_window = source_window();
            const auto consistency = EnvironmentConsistencyPolicy::evaluate(
                {*first.sample, *second.sample}, consistency_request);
            require(consistency.consistent() && consistency.proof,
                    "production filesystem consistency proof was not admitted");
            const auto baseline = coordinator.capture_baseline();

            WindowsFileJournalStore journal_store(root / "journal");
            WindowsFileManagedOpeningFactStore fact_store(root / "facts");
            WindowsFileManagedOpeningAllocationStore allocation_store(root / "allocations");
            WindowsSingleWriterLease lease(root / "journal", account());
            require(journal_store.ready() && fact_store.ready() && allocation_store.ready() &&
                        lease.ready(),
                    "production filesystem stores did not open");
            OperationJournal journal(journal_store);
            require(journal.create(operation(), {0x01}, OperationKind::open).accepted(),
                    "production filesystem journal create failed");
            require(journal.transition_operation(operation(), OperationState::prechecking)
                        .accepted(),
                    "production filesystem prechecking failed");
            require(journal.transition_journal(operation(), JournalState::prechecked).accepted(),
                    "production filesystem prechecked transition failed");
            require(journal.transition_journal(operation(), JournalState::dispatch_intent_persisted)
                        .accepted(),
                    "production filesystem dispatch-intent transition failed");
            const auto descriptor = ReconciliationDescriptor{
                account(), baseline,
                {expect_reconciliation_transition(
                    ReconciliationPredicateKind::history_deal_present, std::nullopt, false,
                    ReconciliationTransition::absent_to_present, 70, source_window())},
                OperationState::filled, operation().trade_id, operation().operation_id, 8};
            require(journal.persist_reconciliation_descriptor(operation(), descriptor).accepted(),
                    "production filesystem descriptor persistence failed");
            DispatchAdmissionBarrier admission(journal, coordinator.graph(),
                                               EnvironmentConsistencyRequest{});
            DispatchAdmissionRequest admission_request;
            admission_request.current_account = account();
            admission_request.environment_proof = consistency.proof;
            auto admitted = admission.admit(operation(), admission_request, lease);
            require(admitted.admitted(), "production filesystem dispatch was not admitted");
            runtime::OneShotDispatchBackend backend;
            TestAccountProbe account_probe;
            TestTransport transport;
            const auto executed = backend.execute(journal, operation(), std::move(*admitted.permit),
                                                  account_probe, lease, transport);
            require(executed.completed() && executed.record && transport.calls == 1,
                    "production filesystem one-shot dispatch did not complete");
            const auto post_dispatch_sample = coordinator.refresh(collection);
            require(post_dispatch_sample.sample.has_value(),
                    "production filesystem post-dispatch observation failed");

            const auto durable_fact = fact_for(
                coordinator.graph(), 5001, 0.05, executed.record->result_source_revision);
            require(fact_store.commit(durable_fact, lease) ==
                        ManagedOpeningFactCommitStatus::committed,
                    "production filesystem B3A fact was not committed");
            ManagedOpeningSourceVerifier verifier(
                journal_store, fact_store, coordinator.graph(),
                ManagedOpeningQuantityDomain{2, 1, 1, 1000, 1000}, lease);
            ManagedOpeningAllocationPublisher publisher(
                verifier, fact_store, allocation_store, journal_store, lease);
            const ManagedOpeningProvenanceRequest replay_request{
                operation(), OperationKind::open, executed.record->revision, 88001};
            const auto prepared = publisher.prepare(replay_request);
            require(prepared.status == ManagedOpeningAllocationPublicationStatus::prepared &&
                        prepared.record,
                    "production filesystem B3C preparation failed");
            require(publisher.publish(prepared.record->key, replay_request).status ==
                        ManagedOpeningAllocationPublicationStatus::published,
                    "production filesystem B3C publication failed");
            const auto later = journal.transition_operation(operation(), OperationState::reconciling);
            require(later.accepted() && later.record &&
                        later.record->result_source_revision == executed.record->result_source_revision,
                    "later lifecycle transition changed immutable result anchor");
        } // Destroy the coordinator/graph, stores, journal, and lease before restart.

        WindowsFileJournalStore restarted_journal(root / "journal");
        WindowsFileManagedOpeningFactStore restarted_facts(root / "facts");
        WindowsFileManagedOpeningAllocationStore restarted_allocations(root / "allocations");
        WindowsSingleWriterLease restarted_lease(root / "journal", account());
        require(restarted_journal.ready() && restarted_facts.ready() &&
                    restarted_allocations.ready() && restarted_lease.ready(),
                "production filesystem restart stores did not open");
        const auto persisted = restarted_journal.load(operation());
        require(persisted.found() && persisted.record->reconciliation_descriptor &&
                    persisted.record->revision > persisted.record->result_source_revision,
                "production filesystem journal lost its result anchor");
        const auto recovered = restarted_allocations.scan(
            account(), restarted_journal, restarted_facts);
        require(recovered.complete() && recovered.records.size() == 1 &&
                    recovered.preparations.empty(),
                "production allocation was not recovered solely from durable stores");
        const auto &entry = recovered.records.front();
        const auto &descriptor = *persisted.record->reconciliation_descriptor;
        const auto window = descriptor.predicates.front().history_window;
        require(window.has_value(), "recovered descriptor lost its history query");
        const ManagedOpeningProvenanceRequest replay_request{
            operation(), OperationKind::open, persisted.record->revision, entry.position_identifier};
        ObservationGraph current_graph(account());
        ObservationBatch current;
        current.account = account();
        current.observed_domains = ObservationDomain::history_deals;
        current.history_deals_window = window;
        current.history_deals = {deal(5001, 0.05)};
        // Only the present full broker history is available. Do not fabricate
        // an empty old snapshot or pad revisions to the journal baseline.
        require(current_graph.apply(current).accepted() && current_graph.revision() == 1,
                "production current history observation failed");
        ManagedOpeningSourceVerifier restarted_verifier(
            restarted_journal, restarted_facts, current_graph,
            ManagedOpeningQuantityDomain{2, 1, 1, 1000, 1000}, restarted_lease);
        ManagedOpeningAllocationPublisher restarted_publisher(
            restarted_verifier, restarted_facts, restarted_allocations,
            restarted_journal, restarted_lease);
        require(restarted_publisher.publish(entry.key, replay_request).status ==
                    ManagedOpeningAllocationPublicationStatus::already_published,
                "current history could not recheck the durable original allocation");

        // The current complete history may add a new receipt in the current
        // graph. B3B accepts it only together with the durable old receipt.
        current.history_deals.push_back(deal(5002, 0.03));
        require(current_graph.apply(current).accepted(), "post-restart late fill poll failed");
        const auto new_fact = fact_for(
            current_graph, 5002, 0.03, persisted.record->result_source_revision);
        require(restarted_facts.commit(new_fact, restarted_lease) ==
                    ManagedOpeningFactCommitStatus::committed,
                "locally valid late-fill fact was not persisted");
        const auto extended = restarted_verifier.verify(replay_request);
        require(extended.found() &&
                    extended.proof->deal_tickets() ==
                        std::vector<std::uint64_t>{5001, 5002},
                "bounded cross-instance partial fill was not verified");

        ManagedOpeningProvenanceProducer producer(
            restarted_journal, restarted_facts, restarted_allocations,
            restarted_verifier, restarted_lease);
        const auto exact_a_selector = ManagedOpeningProvenanceSelector{
            ManagedOpeningProvenanceLookupKind::exact_historical, operation(),
            entry.key.operation_revision, entry.key.frontier_revision,
            0};
        const auto exact_a = producer.verify(exact_a_selector);
        require(exact_a.found() &&
                    exact_a.proof->scope() == ManagedOpeningProofScope::historical &&
                    exact_a.proof->frontier_revision() == entry.key.frontier_revision,
                "trusted producer did not preserve historical frontier A after fill B");

        const auto current_before_b = producer.verify(
            ManagedOpeningProvenanceSelector{
                ManagedOpeningProvenanceLookupKind::current, operation(),
                entry.key.operation_revision, 0, entry.position_identifier});
        require(current_before_b.status == ManagedOpeningProvenanceStatus::unavailable,
                "current lookup treated unpublished compatible successor as evidence failure");

        const auto prepared_b = restarted_publisher.prepare(replay_request);
        require(prepared_b.status == ManagedOpeningAllocationPublicationStatus::prepared &&
                    prepared_b.record,
                "cross-instance successor preparation failed");
        const auto published_b =
            restarted_publisher.publish(prepared_b.record->key, replay_request);
        if (published_b.status != ManagedOpeningAllocationPublicationStatus::published)
            std::cerr << "cross-instance successor status="
                      << static_cast<unsigned>(published_b.status)
                      << " error=" << restarted_allocations.last_error() << '\n';
        require(published_b.status == ManagedOpeningAllocationPublicationStatus::published,
                "cross-instance successor publication failed");
        const auto current_after_b = producer.verify(
            ManagedOpeningProvenanceSelector{
                ManagedOpeningProvenanceLookupKind::current, operation(),
                entry.key.operation_revision, 0, entry.position_identifier});
        require(current_after_b.found() &&
                    current_after_b.proof->scope() == ManagedOpeningProofScope::current &&
                    current_after_b.proof->frontier_revision() !=
                        entry.key.frontier_revision,
                "trusted producer did not select the published current frontier B");
        const auto final = restarted_allocations.scan(
            account(), restarted_journal, restarted_facts);
        require(final.complete() && final.records.size() == 2 && final.preparations.empty(),
                "cross-instance successor did not survive publication");

        // Exercise producer decisions against controlled namespace views while
        // retaining the real journal, B3A facts, graph, and B3B verifier.
        MemoryOpeningAllocationStore memory_allocations;
        memory_allocations.records = final.records;
        ManagedOpeningProvenanceProducer memory_producer(
            restarted_journal, restarted_facts, memory_allocations,
            restarted_verifier, restarted_lease);
        const auto current_selector = ManagedOpeningProvenanceSelector{
            ManagedOpeningProvenanceLookupKind::current, operation(),
            entry.key.operation_revision, 0, entry.position_identifier};
        const auto exact_b_selector = ManagedOpeningProvenanceSelector{
            ManagedOpeningProvenanceLookupKind::exact_historical, operation(),
            entry.key.operation_revision, final.records.back().key.frontier_revision, 0};

        auto mismatched_digest = final.records.back();
        ++mismatched_digest.evidence_digest;
        memory_allocations.records = {mismatched_digest};
        const auto digest_current = memory_producer.verify(current_selector);
        require(digest_current.status == ManagedOpeningProvenanceStatus::invalid_evidence &&
                    !digest_current.found() && !digest_current.proof,
                "current lookup accepted same-ticket evidence with a mismatched digest");
        const auto digest_exact = memory_producer.verify(exact_b_selector);
        require(digest_exact.status == ManagedOpeningProvenanceStatus::invalid_evidence &&
                    !digest_exact.found() && !digest_exact.proof,
                "historical lookup accepted same-ticket evidence with a mismatched digest");

        memory_allocations.records.clear();
        const auto no_allocation = memory_producer.verify(current_selector);
        require(no_allocation.status == ManagedOpeningProvenanceStatus::unavailable &&
                    !no_allocation.found() && !no_allocation.proof,
                "valid sources without an allocation were not reported unavailable");
        const auto missing_exact = memory_producer.verify(
            ManagedOpeningProvenanceSelector{
                ManagedOpeningProvenanceLookupKind::exact_historical, operation(),
                entry.key.operation_revision,
                final.records.back().key.frontier_revision + 1000, 0});
        require(missing_exact.status == ManagedOpeningProvenanceStatus::unavailable &&
                    !missing_exact.found() && !missing_exact.proof,
                "missing exact frontier was not reported unavailable");

        memory_allocations.records = {final.records.back()};
        const auto wrong_anchor = memory_producer.verify(
            ManagedOpeningProvenanceSelector{
                ManagedOpeningProvenanceLookupKind::current, operation(),
                entry.key.operation_revision + 1, 0, entry.position_identifier});
        require(wrong_anchor.status == ManagedOpeningProvenanceStatus::invalid_evidence &&
                    !wrong_anchor.found() && !wrong_anchor.proof,
                "wrong immutable result-source revision produced a proof");
        const auto wrong_position = memory_producer.verify(
            ManagedOpeningProvenanceSelector{
                ManagedOpeningProvenanceLookupKind::current, operation(),
                entry.key.operation_revision, 0, entry.position_identifier + 1});
        require(wrong_position.status == ManagedOpeningProvenanceStatus::invalid_evidence &&
                    !wrong_position.found() && !wrong_position.proof,
                "wrong position identity produced a proof");

        memory_allocations.records = {final.records.back(), final.records.back()};
        const auto duplicate = memory_producer.verify(current_selector);
        require(duplicate.status == ManagedOpeningProvenanceStatus::invalid_evidence &&
                    !duplicate.found() && !duplicate.proof,
                "duplicate current frontiers produced a proof");

        auto older_with_larger_discriminator = final.records.front();
        older_with_larger_discriminator.key.frontier_revision =
            final.records.back().key.frontier_revision + 1000;
        memory_allocations.records = {older_with_larger_discriminator, final.records.back()};
        const auto source_complete_current = memory_producer.verify(current_selector);
        require(source_complete_current.found() &&
                    source_complete_current.proof->frontier_revision() ==
                        final.records.back().key.frontier_revision,
                "current lookup selected the largest discriminator instead of source completeness");

        memory_allocations.records = {final.records.back(), mismatched_digest};
        const auto incomparable = memory_producer.verify(current_selector);
        require(incomparable.status == ManagedOpeningProvenanceStatus::invalid_evidence &&
                    !incomparable.found() && !incomparable.proof,
                "incomparable current frontiers produced a proof");

        memory_allocations.records.clear();
        memory_allocations.scan_status = ManagedOpeningAllocationScanStatus::invalid_record;
        const auto malformed_namespace = memory_producer.verify(current_selector);
        require(malformed_namespace.status == ManagedOpeningProvenanceStatus::invalid_evidence &&
                    !malformed_namespace.found() && !malformed_namespace.proof,
                "malformed allocation namespace produced a proof");
        memory_allocations.scan_status = ManagedOpeningAllocationScanStatus::complete;

        const auto legacy = memory_producer.verify(replay_request);
        require(legacy.status == ManagedOpeningProvenanceStatus::invalid_request &&
                    !legacy.found() && !legacy.proof,
                "legacy unscoped producer request was not rejected");

        MemoryOpeningFactStore missing_facts;
        ManagedOpeningSourceVerifier missing_fact_verifier(
            restarted_journal, missing_facts, current_graph,
            ManagedOpeningQuantityDomain{2, 1, 1, 1000, 1000}, restarted_lease);
        memory_allocations.records = {final.records.back()};
        ManagedOpeningProvenanceProducer missing_fact_producer(
            restarted_journal, missing_facts, memory_allocations,
            missing_fact_verifier, restarted_lease);
        const auto missing_fact = missing_fact_producer.verify(current_selector);
        require(missing_fact.status == ManagedOpeningProvenanceStatus::invalid_evidence &&
                    !missing_fact.found() && !missing_fact.proof,
                "missing B3A fact produced a proof");

        ObservationGraph contradictory_graph(account());
        ObservationBatch contradictory_batch = current;
        contradictory_batch.history_deals = {deal(5001, 0.04), deal(5002, 0.03)};
        require(contradictory_graph.apply(contradictory_batch).accepted(),
                "contradictory graph fixture was rejected");
        ManagedOpeningSourceVerifier contradictory_verifier(
            restarted_journal, restarted_facts, contradictory_graph,
            ManagedOpeningQuantityDomain{2, 1, 1, 1000, 1000}, restarted_lease);
        memory_allocations.records.clear();
        ManagedOpeningProvenanceProducer contradictory_producer(
            restarted_journal, restarted_facts, memory_allocations,
            contradictory_verifier, restarted_lease);
        const auto contradictory_source = contradictory_producer.verify(current_selector);
        require(contradictory_source.status == ManagedOpeningProvenanceStatus::invalid_evidence &&
                    !contradictory_source.found() && !contradictory_source.proof,
                "contradictory B3B source without allocation was reported unavailable");

        TestLease revoked_lease;
        revoked_lease.held = false;
        ManagedOpeningSourceVerifier revoked_verifier(
            restarted_journal, restarted_facts, current_graph,
            ManagedOpeningQuantityDomain{2, 1, 1, 1000, 1000}, revoked_lease);
        ManagedOpeningProvenanceProducer revoked_producer(
            restarted_journal, restarted_facts, memory_allocations,
            revoked_verifier, revoked_lease);
        const auto revoked = revoked_producer.verify(current_selector);
        require(revoked.status == ManagedOpeningProvenanceStatus::lease_not_held &&
                    !revoked.found() && !revoked.proof,
                "stale producer lease did not fail closed");

        memory_allocations.records = {final.records.back()};
        const auto reject_mid_verification_transfer =
            [&](const ManagedOpeningProvenanceSelector &selector, const char *message) {
                TestLease transfer_lease;
                transfer_lease.transfer_after_inner_callback = true;
                ManagedOpeningSourceVerifier transfer_verifier(
                    restarted_journal, restarted_facts, current_graph,
                    ManagedOpeningQuantityDomain{2, 1, 1, 1000, 1000}, transfer_lease);
                ManagedOpeningProvenanceProducer transfer_producer(
                    restarted_journal, restarted_facts, memory_allocations,
                    transfer_verifier, transfer_lease);
                const auto transferred = transfer_producer.verify(selector);
                require(transferred.status == ManagedOpeningProvenanceStatus::lease_not_held &&
                            !transferred.found() && !transferred.proof &&
                            transfer_lease.transfers == 1,
                        message);
            };
        reject_mid_verification_transfer(
            current_selector,
            "current producer lookup accepted a lease transferred during verification");
        reject_mid_verification_transfer(
            exact_b_selector,
            "historical producer lookup accepted a lease transferred during verification");

        const auto unchanged = restarted_allocations.load(entry.key);
        require(unchanged.found() && *unchanged.record == entry,
                "cross-instance successor rewrote the historical allocation");
    } catch (...) {
        std::filesystem::remove_all(root, cleanup_error);
        throw;
    }
    std::filesystem::remove_all(root, cleanup_error);
}

void survives_filesystem_store_reload() {
    const auto root = std::filesystem::temp_directory_path() /
                      "mt5bridge-b3b-source-reload";
    std::error_code cleanup_error;
    std::filesystem::remove_all(root, cleanup_error);
    try {
        std::vector<ManagedOpeningDealFact> retained;
        with_graph({deal(5001, 0.05)}, [&](const auto &graph, const auto &baseline) {
            retained.push_back(fact_for(graph, 5001, 0.05, 1));
            const auto record = journal_record(baseline, {5001}, 1);
            WindowsFileJournalStore journal_store(root / "journal");
            WindowsFileManagedOpeningFactStore fact_store(root / "facts");
            require(journal_store.ready() && fact_store.ready(),
                    "filesystem source stores did not open");
            WindowsSingleWriterLease lease(root / "journal", account());
            require(lease.ready(), "filesystem source lease did not open");
            require(fact_store.commit(retained.front(), lease) ==
                        ManagedOpeningFactCommitStatus::committed,
                    "durable source fact was not committed");
            const auto journal_status = journal_store.commit(record, std::nullopt);
            if (journal_status != StoreCommitStatus::committed)
                std::cerr << "journal reload fixture commit failed: "
                          << journal_store.last_error() << '\n';
            require(journal_status == StoreCommitStatus::committed,
                    "durable source journal was not committed");
        });

        with_graph({deal(5001, 0.05)}, [&](const auto &recovered_graph, const auto &) {
            WindowsFileJournalStore journal_store(root / "journal");
            WindowsFileManagedOpeningFactStore fact_store(root / "facts");
            WindowsSingleWriterLease lease(root / "journal", account());
            require(journal_store.ready() && fact_store.ready() && lease.ready(),
                    "restarted filesystem source stores did not open");
            ManagedOpeningSourceVerifier verifier(
                journal_store, fact_store, recovered_graph,
                ManagedOpeningQuantityDomain{2, 1, 1, 1000, 1000}, lease);
            require(verifier.verify({operation(), OperationKind::open, 1, 88001}).found(),
                    "durable source chain was not recovered after store restart");
        });
    } catch (...) {
        std::filesystem::remove_all(root, cleanup_error);
        throw;
    }
    std::filesystem::remove_all(root, cleanup_error);
}
#endif

/// \brief Locks the non-authoritative source digest algorithm to a golden vector.
/// \return No value; throws when fixed canonical inputs change unexpectedly.
void preserves_source_digest_golden_vector() {
    mt5bridge::dispatch::detail::ManagedOpeningSourceDigest digest;
    digest.add_text("mt5bridge-golden");
    digest.add_u64(UINT64_C(0x0123456789abcdef));
    digest.add_bytes({0, 1, 2, 255});
    require(digest.value() == UINT64_C(0x79d8ea7db41dd3fa),
            "managed opening source digest golden vector changed");
}

} // namespace

int main(int argc, char **argv) {
#if defined(_WIN32)
    if (argc == 3 && std::string(argv[1]) == "--cross-process-recovery")
        return cross_process_recovery_child(argv[2]);
#endif
    try {
        preserves_source_digest_golden_vector();
        accepts_only_independent_source_chain();
        rejects_missing_or_rewritten_sources();
        rejects_identity_and_history_contradictions();
        survives_graph_restart_but_not_lease_revocation();
        accepts_idempotent_repoll_without_rewriting_receipt();
        rejects_newer_complete_history_contradictions();
        accepts_later_partial_fill_at_stable_source_revision();
        rejects_fabricated_graph_recovery();
        accepts_production_reachable_one_shot_result();
        rejects_invalid_requests_and_store_failures();
        rejects_non_causal_or_stale_history_evidence();
        rejects_unreconstructable_lifecycle_and_volume_states();
#if defined(_WIN32)
        accepts_two_process_cross_instance_recovery(argv[0]);
        accepts_production_reachable_filesystem_allocation();
        survives_filesystem_store_reload();
#endif
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
