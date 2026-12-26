/// \file managed_opening_source_verifier.cpp
/// \brief Implements fenced authoritative OPEN source verification.

#include "managed_opening_source_verifier.hpp"
#include "typed_managed_open_binding.hpp"

#include "managed_opening_source_digest.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <utility>

namespace mt5bridge::dispatch {
namespace {

constexpr std::uint64_t kRequiredDealFields =
    MT5BRIDGE_DEAL_KNOWN_TICKET | MT5BRIDGE_DEAL_KNOWN_ORDER_TICKET |
    MT5BRIDGE_DEAL_KNOWN_POSITION_ID | MT5BRIDGE_DEAL_KNOWN_TYPE |
    MT5BRIDGE_DEAL_KNOWN_ENTRY | MT5BRIDGE_DEAL_KNOWN_VOLUME |
    MT5BRIDGE_DEAL_KNOWN_TIME;

std::optional<BrokerPositionDirection> direction_for_type(std::uint32_t type) {
    // MT5 DEAL_TYPE_BUY/POSITION_TYPE_BUY are 0; SELL values are 1.
    if (type == 0)
        return BrokerPositionDirection::buy;
    if (type == 1)
        return BrokerPositionDirection::sell;
    return std::nullopt;
}

const Mt5DealSnapshot *find_deal(const std::vector<Mt5DealSnapshot> &deals,
                                 std::uint64_t ticket) {
    for (const auto &deal : deals)
        if (deal.ticket == ticket)
            return &deal;
    return nullptr;
}

bool same_window(const ObservationWindow &left, const ObservationWindow &right) {
    return left.from_msc == right.from_msc && left.to_msc == right.to_msc;
}

ManagedOpeningSourceVerificationResult invalid_evidence() {
    return {ManagedOpeningSourceVerificationStatus::invalid_evidence, std::nullopt};
}

/// \brief Tests whether the newest complete sample covering a deal timestamp
/// still contains that exact ticket.
/// \param graph Current accumulated observation graph.
/// \param deal Broker deal whose current presence must be confirmed.
/// \return True when the deal evidence and latest relevant coverage revisions
/// are identical.
bool latest_complete_sample_contains(const ObservationGraph &graph,
                                     const Mt5DealSnapshot &deal) {
    const auto evidence_revision =
        graph.history_deal_evidence_revision(deal.ticket);
    return evidence_revision != 0 &&
           evidence_revision ==
               graph.history_deal_latest_coverage_revision_at(deal.time_msc);
}

} // namespace

ObservationWindow opening_fact_window(ObservationWindow declared, bool returning,
                                      std::int64_t deal_time_msc) {
    if (returning)
        declared.to_msc = (std::max)(declared.to_msc, deal_time_msc);
    return declared;
}

ManagedOpeningSourceVerificationResult ManagedOpeningSourceVerifier::verify_locked(
    const ManagedOpeningProvenanceRequest &request) const {
    const auto &journal_store = journal_store_;
    const auto &fact_store = fact_store_;
    const auto &graph = graph_;
    if (!quantity_domain_.valid() || !graph.bound() ||
        graph.account_key() != request.operation_key.account)
        return invalid_evidence();

    const auto journal = journal_store.load(request.operation_key);
    switch (journal.status) {
    case StoreLoadStatus::not_found:
        return {ManagedOpeningSourceVerificationStatus::unavailable, std::nullopt};
    case StoreLoadStatus::invalid_record:
        return invalid_evidence();
    case StoreLoadStatus::io_error:
        return {ManagedOpeningSourceVerificationStatus::io_error, std::nullopt};
    case StoreLoadStatus::found:
        break;
    }
    if (!journal.record || !journal.record->valid())
        return invalid_evidence();
    const auto &record = *journal.record;
    const bool managed = typed_open_source_available(record);
    if (record.key != request.operation_key || record.operation_kind != OperationKind::open ||
        record.revision != request.operation_revision ||
        !journal_at_least_result_persisted(record.journal_state) ||
        record.result_payload.empty() ||
        record.result_source_revision == 0 ||
        record.result_source_revision > record.revision ||
        (!managed && (record.journal_state != JournalState::result_persisted ||
                      (record.operation_state != OperationState::accepted &&
                       record.operation_state != OperationState::reconciling))) ||
        !record.reconciliation_descriptor)
        return invalid_evidence();
    const auto &descriptor = *record.reconciliation_descriptor;
    if (!descriptor.valid() || descriptor.account != request.operation_key.account ||
        descriptor.trade_id != request.operation_key.trade_id ||
        descriptor.operation_id != request.operation_key.operation_id ||
        descriptor.baseline.account() != request.operation_key.account ||
        descriptor.baseline.graph_instance_id() == 0)
        return invalid_evidence();
    const bool same_graph_instance =
        descriptor.baseline.graph_instance_id() == graph.instance_id();
    if (same_graph_instance &&
        descriptor.baseline.graph_revision() > graph.revision())
        return invalid_evidence();

    std::vector<std::uint64_t> bound_deal_tickets;
    std::optional<ObservationWindow> declared_window;
    std::set<std::uint64_t> distinct_bound_tickets;
    if (record.order_first && !managed)
        return invalid_evidence();
    const auto correlations = record.observation_bindings();
    bool has_bound_anchor = false;
    for (const auto &predicate : descriptor.predicates) {
        if (predicate.kind != ReconciliationPredicateKind::history_deal_present)
            continue;
        if (!predicate.history_window || !predicate.history_window->valid() ||
            !predicate.baseline_present || *predicate.baseline_present ||
            predicate.expected_transition != ReconciliationTransition::absent_to_present)
            return invalid_evidence();
        if (declared_window && !same_window(*declared_window, *predicate.history_window))
            return invalid_evidence();
        declared_window = predicate.history_window;

        std::uint64_t ticket = predicate.ticket;
        if (ticket == 0) {
            has_bound_anchor = true;
            const auto binding = std::find_if(
                correlations.begin(), correlations.end(),
                [&predicate](const auto &candidate) {
                    return candidate.correlation_id == predicate.correlation_id;
                });
            if (binding == correlations.end() || !binding->valid())
                return invalid_evidence();
            ticket = binding->broker_ticket;
        }
        if (ticket == 0 || !distinct_bound_tickets.insert(ticket).second)
            return invalid_evidence();
        bound_deal_tickets.push_back(ticket);
    }
    if (!has_bound_anchor || bound_deal_tickets.empty() || !declared_window)
        return invalid_evidence();
    if (descriptor.baseline.history_deals_revision() == 0 ||
        (same_graph_instance &&
         !graph.history_deals_covered_at_exact(
             *declared_window, descriptor.baseline.history_deals_revision())))
        return invalid_evidence();

    // Every binding must originate from an unknown-ticket predicate. This is
    // the private transport trust boundary; fabricated extra correlations are
    // never accepted merely because the journal record is structurally valid.
    for (const auto &binding : record.reconciliation_bindings) {
        const auto predicate = std::find_if(
            descriptor.predicates.begin(), descriptor.predicates.end(),
            [&binding](const auto &candidate) {
                return candidate.ticket == 0 &&
                       candidate.correlation_id == binding.correlation_id;
            });
        if (predicate == descriptor.predicates.end())
            return invalid_evidence();
    }

    const auto history_deals = graph.history_deals();
    if (graph.domain_revision(ObservationDomain::history_deals) == 0)
        return invalid_evidence();

    std::uint64_t order_ticket = 0;
    std::optional<BrokerPositionDirection> direction;
    for (const auto ticket : bound_deal_tickets) {
        const auto *deal = find_deal(history_deals, ticket);
        if (!deal || (deal->known_fields & kRequiredDealFields) != kRequiredDealFields ||
            deal->entry != static_cast<std::uint32_t>(BrokerDealEntry::in) ||
            deal->position_id != request.position_identifier ||
            deal->time_msc < declared_window->from_msc ||
            (!record.order_first && deal->time_msc > declared_window->to_msc) ||
            (record.order_first && (deal->time_msc != record.order_first->time_msc ||
                                    deal->position_id != record.order_first->position)) ||
            !latest_complete_sample_contains(graph, *deal) ||
            (same_graph_instance &&
             graph.history_deal_evidence_revision(ticket) <=
                 descriptor.baseline.history_deals_revision()) ||
            (same_graph_instance &&
             graph.history_deal_first_evidence_revision(ticket) <=
                 descriptor.baseline.history_deals_revision()) ||
            !graph.history_deals_covered_at_exact(
                *declared_window, graph.history_deal_evidence_revision(ticket)))
            return invalid_evidence();
        const auto candidate_direction = direction_for_type(deal->type);
        if (!candidate_direction)
            return invalid_evidence();
        if (order_ticket == 0)
            order_ticket = deal->order_ticket;
        if (deal->order_ticket != order_ticket)
            return invalid_evidence();
        if (direction && *direction != *candidate_direction)
            return invalid_evidence();
        direction = candidate_direction;
    }
    if (order_ticket == 0 || !direction)
        return invalid_evidence();

    const bool extended = managed && (record.order_first || descriptor.predicates.front().kind ==
        ReconciliationPredicateKind::broker_order_present);
    if (managed && (record.reconciliation_bindings.front().correlation_id != 1 ||
                      record.reconciliation_bindings.front().broker_ticket != order_ticket))
        return invalid_evidence();
    const auto authoritative_deals = graph.deals_for_order(order_ticket);
    if (authoritative_deals.empty())
        return invalid_evidence();
    std::map<std::uint64_t, const Mt5DealSnapshot *> deals_by_ticket;
    for (const auto &deal : authoritative_deals) {
        const auto required = opening_fact_window(*declared_window, extended, deal.time_msc);
        if ((deal.known_fields & kRequiredDealFields) != kRequiredDealFields ||
            deal.entry != static_cast<std::uint32_t>(BrokerDealEntry::in) ||
            deal.position_id != request.position_identifier ||
            deal.time_msc < declared_window->from_msc ||
            (!extended && deal.time_msc > declared_window->to_msc) ||
            (extended && graph.history_deal_evidence_revision(deal.ticket) !=
                              graph.domain_revision(ObservationDomain::history_deals)) ||
            direction_for_type(deal.type) != direction ||
            !latest_complete_sample_contains(graph, deal) ||
            (same_graph_instance &&
             graph.history_deal_evidence_revision(deal.ticket) <=
                 descriptor.baseline.history_deals_revision()) ||
            (same_graph_instance &&
             graph.history_deal_first_evidence_revision(deal.ticket) <=
                 descriptor.baseline.history_deals_revision()) ||
            !graph.history_deals_covered_at_exact(
                required, graph.history_deal_evidence_revision(deal.ticket)) ||
            !deals_by_ticket.emplace(deal.ticket, &deal).second)
            return invalid_evidence();
    }
    const auto positions = graph.positions_for_identifier(request.position_identifier);
    if (positions.size() > 1)
        return invalid_evidence();
    if (positions.size() == 1 &&
        (positions.front().known_fields & MT5BRIDGE_POSITION_KNOWN_TYPE) != 0) {
        const auto position_direction = direction_for_type(positions.front().type);
        if (!position_direction || position_direction != direction)
            return invalid_evidence();
    }
    for (const auto &deal : graph.deals_for_position(request.position_identifier)) {
        if (deal.time_msc < declared_window->from_msc ||
            (!extended && deal.time_msc > declared_window->to_msc))
            continue;
        if (deal.order_ticket != order_ticket)
            return invalid_evidence();
    }
    for (const auto ticket : bound_deal_tickets)
        if (deals_by_ticket.find(ticket) == deals_by_ticket.end())
            return invalid_evidence();

    const auto facts_scan = fact_store.scan(request.operation_key.account);
    if (facts_scan.status == ManagedOpeningFactScanStatus::io_error)
        return {ManagedOpeningSourceVerificationStatus::io_error, std::nullopt};
    if (facts_scan.status != ManagedOpeningFactScanStatus::complete)
        return invalid_evidence();
    std::vector<ManagedOpeningDealFact> facts;
    std::set<std::uint64_t> fact_tickets;
    for (const auto &fact : facts_scan.facts) {
        if (fact.operation_key() != request.operation_key)
            continue;
        if (!fact.valid() ||
            fact.operation_revision() != record.result_source_revision ||
            fact.position_identifier() != request.position_identifier ||
            fact.order_ticket() != order_ticket ||
            !same_window(
                {fact.admission_receipt().history_window_from_msc,
                 fact.admission_receipt().history_window_to_msc},
                opening_fact_window(*declared_window, extended, fact.deal_time_msc())) ||
            (record.order_first && fact.deal_ticket() == record.order_first->deal &&
             fact.quantity().managed_logical_units() != record.order_first->nanolots) ||
            !fact_tickets.insert(fact.deal_ticket()).second)
            return invalid_evidence();
        const auto deal_it = deals_by_ticket.find(fact.deal_ticket());
        if (deal_it == deals_by_ticket.end())
            return invalid_evidence();
        const auto &deal = *deal_it->second;
        const auto &receipt = fact.admission_receipt();
        const auto current_evidence_revision =
            graph.history_deal_evidence_revision(fact.deal_ticket());
        const bool original_graph_receipt =
            receipt.graph_instance_id == descriptor.baseline.graph_instance_id();
        const bool current_graph_receipt = receipt.graph_instance_id == graph.instance_id();
        const bool current_receipt_is_causal =
            current_graph_receipt &&
            graph.history_deal_first_evidence_revision(fact.deal_ticket()) ==
                receipt.source_revision &&
            graph.history_deals_covered_at_exact(
                {receipt.history_window_from_msc, receipt.history_window_to_msc},
                receipt.source_revision);
        // A restarted graph may contribute only a receipt that it can prove
        // from its own first complete observation. It cannot claim the old
        // graph's baseline by selecting a matching numeric revision.
        // A typed operation may have crashed after writing a receipt in an
        // intermediate process. Never compare its clock with this graph's:
        // require the same immutable result and a fresh complete source set.
        if ((!original_graph_receipt && !current_graph_receipt && !managed) ||
            receipt.history_coverage_revision != receipt.source_revision ||
            (original_graph_receipt &&
             receipt.source_revision <= descriptor.baseline.history_deals_revision()) ||
            (current_graph_receipt && !current_receipt_is_causal) ||
            (same_graph_instance && current_evidence_revision < receipt.source_revision) ||
            !graph.history_deals_covered_at_exact(
                {receipt.history_window_from_msc, receipt.history_window_to_msc},
                current_evidence_revision))
            return invalid_evidence();
        const auto deal_direction = direction_for_type(deal.type);
        const auto &quantity = fact.quantity();
        const bool quantity_domain_matches =
            quantity.canonical_scale() == quantity_domain_.canonical_scale &&
            quantity.broker_step_units() == quantity_domain_.broker_step_units &&
            quantity.integer_step_count() != 0 &&
            quantity.managed_logical_units() / quantity.integer_step_count() ==
                quantity_domain_.managed_logical_units_per_step;
        if (!deal_direction || !quantity_domain_matches ||
            fact.direction() != *deal_direction ||
            fact.entry() != BrokerDealEntry::in || fact.deal_time_msc() != deal.time_msc ||
            !matches_managed_opening_quantity(deal.volume, quantity))
            return invalid_evidence();
        facts.push_back(fact);
    }
    if (facts.empty() || facts.size() != deals_by_ticket.size())
        return invalid_evidence();
    std::sort(facts.begin(), facts.end(), [](const auto &left, const auto &right) {
        return left.deal_ticket() < right.deal_ticket();
    });
    const auto frontier = ManagedOpeningExecutionFrontier::create(facts);
    if (!frontier)
        return invalid_evidence();
    if (descriptor.requested_volume == 0 ||
        frontier->cumulative_managed_logical_units() > descriptor.requested_volume ||
        (record.settled_volume != 0 &&
         !(managed && record.operation_state == OperationState::partially_filled &&
           !record.remainder_final &&
           record.settled_volume < frontier->cumulative_managed_logical_units()) &&
         record.settled_volume != frontier->cumulative_managed_logical_units()))
        return invalid_evidence();

    detail::ManagedOpeningSourceDigest digest;
    digest.add_text("mt5bridge-managed-opening-source-v2");
    digest.add_text(request.operation_key.account.server);
    digest.add_u64(request.operation_key.account.login);
    digest.add_u64(request.operation_key.trade_id);
    digest.add_u64(request.operation_key.operation_id);
    digest.add_u64(request.position_identifier);
    digest.add_u64(order_ticket);
    digest.add_u64(static_cast<std::uint64_t>(record.operation_kind));
    digest.add_u64(record.result_source_revision);
    digest.add_bytes(record.request_payload);
    digest.add_bytes(record.result_payload);
    if (record.order_first) {
        digest.add_text("order-first-v11");
        digest.add_u64(record.order_first->deal);
        digest.add_u64(record.order_first->position);
        digest.add_u64(record.order_first->nanolots);
        digest.add_u64(static_cast<std::uint64_t>(record.order_first->setup_msc));
        digest.add_u64(static_cast<std::uint64_t>(record.order_first->time_msc));
    }
    digest.add_u64(descriptor.baseline.graph_instance_id());
    digest.add_u64(descriptor.baseline.graph_revision());
    digest.add_u64(descriptor.baseline.history_deals_revision());
    digest.add_u64(descriptor.trade_id);
    digest.add_u64(descriptor.operation_id);
    digest.add_u64(descriptor.requested_volume);
    digest.add_u64(static_cast<std::uint64_t>(descriptor.settled_state));
    digest.add_u64(static_cast<std::uint64_t>(descriptor.predicates.size()));
    for (const auto &predicate : descriptor.predicates) {
        digest.add_u64(static_cast<std::uint64_t>(predicate.kind));
        digest.add_u64(predicate.ticket);
        digest.add_u64(predicate.history_window
                           ? static_cast<std::uint64_t>(predicate.history_window->from_msc)
                           : 0);
        digest.add_u64(predicate.history_window
                           ? static_cast<std::uint64_t>(predicate.history_window->to_msc)
                           : 0);
        digest.add_u64(predicate.baseline_present
                           ? (*predicate.baseline_present ? 2U : 1U)
                           : 0U);
        digest.add_u64(predicate.correlation_id);
        digest.add_u64(static_cast<std::uint64_t>(predicate.expected_transition));
    }
    digest.add_u64(static_cast<std::uint64_t>(record.reconciliation_bindings.size()));
    for (const auto &binding : record.reconciliation_bindings) {
        digest.add_u64(binding.correlation_id);
        digest.add_u64(binding.broker_ticket);
    }
    digest.add_u64(static_cast<std::uint64_t>(declared_window->from_msc));
    digest.add_u64(static_cast<std::uint64_t>(declared_window->to_msc));
    std::vector<std::uint64_t> deal_tickets;
    deal_tickets.reserve(facts.size());
    for (const auto &fact : facts) {
        const auto *deal = deals_by_ticket.at(fact.deal_ticket());
        digest.add_u64(deal->ticket);
        digest.add_u64(deal->order_ticket);
        digest.add_u64(deal->position_id);
        digest.add_u64(deal->type);
        digest.add_u64(deal->entry);
        std::uint64_t volume_bits = 0;
        std::memcpy(&volume_bits, &deal->volume, sizeof(volume_bits));
        digest.add_u64(volume_bits);
        digest.add_u64(static_cast<std::uint64_t>(deal->time_msc));
        digest.add_bytes(fact.canonical_bytes());
        deal_tickets.push_back(fact.deal_ticket());
    }
    VerifiedManagedOpeningSourceFact proof(
        request.operation_key, record.result_source_revision,
        request.position_identifier, std::move(deal_tickets),
        frontier->cumulative_managed_logical_units(), digest.value());
    return proof.valid()
               ? ManagedOpeningSourceVerificationResult{
                     ManagedOpeningSourceVerificationStatus::found, std::move(proof)}
               : invalid_evidence();
}

ManagedOpeningSourceVerificationResult ManagedOpeningSourceVerifier::verify(
    const ManagedOpeningProvenanceRequest &request) const {
    if (!request.valid())
        return {ManagedOpeningSourceVerificationStatus::invalid_request, std::nullopt};
    const auto token = lease_.held_fencing_token(request.operation_key.account);
    if (!token)
        return {ManagedOpeningSourceVerificationStatus::lease_not_held, std::nullopt};

    ManagedOpeningSourceVerificationResult result{
        ManagedOpeningSourceVerificationStatus::lease_not_held, std::nullopt};
    const bool fenced = lease_.with_fencing_capability(
        request.operation_key.account, *token, [&] {
            result = verify_locked(request);
        });
    return fenced ? result
                  : ManagedOpeningSourceVerificationResult{
                        ManagedOpeningSourceVerificationStatus::lease_not_held,
                        std::nullopt};
}

} // namespace mt5bridge::dispatch
