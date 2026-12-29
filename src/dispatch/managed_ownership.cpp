/// \file managed_ownership.cpp
/// \brief Joins the immutable result, broker history and fenced opening evidence.

#include "managed_ownership.hpp"
#include "managed_quantity.hpp"
#if defined(MT5BRIDGE_LEASE_TEST_HOOKS)
#include "file_journal_store_test_support.hpp"
#endif

#include <algorithm>
#include <map>
#include <set>

namespace mt5bridge::dispatch {

namespace {

/// \brief Require an immutable order and a proved deal, not presentation metadata.
bool has_tickets(const OperationRecord &record) {
    return !record.reconciliation_bindings.empty() && record.deal_anchor() &&
           record.reconciliation_bindings[0].correlation_id == 1 &&
           record.result_source_revision && !record.result_payload.empty();
}

/// \brief One unique ticket across the active and historical snapshots.
const Mt5OrderSnapshot *find_order(const ObservationBatch &batch, std::uint64_t ticket,
                                   bool &active) {
    const Mt5OrderSnapshot *row = nullptr;
    for (const auto *rows : {&batch.active_orders, &batch.history_orders}) {
        for (const auto &candidate : *rows) {
            if (!(candidate.known_fields & MT5BRIDGE_ORDER_KNOWN_TICKET))
                return nullptr;
            if (candidate.ticket != ticket)
                continue;
            if (row)
                return nullptr;
            row = &candidate;
            active = rows == &batch.active_orders;
        }
    }
    return row;
}

} // namespace

ManagedOrderEvidence managed_order_evidence(const OperationRecord &record,
    const ObservationBatch &batch, std::uint64_t position_id, std::uint64_t executed) {
    using Evidence = ManagedOrderEvidence;
    const auto binding = decode_typed_managed_open_binding(record.request_payload);
    if (!binding || binding->cancel || !record.reconciliation_descriptor ||
        record.reconciliation_descriptor->predicates.empty() ||
        ((!record.order_first || executed) && (!has_tickets(record) || !position_id)) ||
        record.reconciliation_bindings.empty() || executed > binding->logical_volume ||
        batch.account != record.key.account ||
        !observes(batch.observed_domains, ObservationDomain::history_orders) ||
        !observes(batch.observed_domains, ObservationDomain::active_orders))
        return Evidence::inconsistent;
    const auto ticket = record.reconciliation_bindings.front().broker_ticket;
    const auto &window = record.reconciliation_descriptor->predicates.front().history_window;
    if (!window || !batch.history_orders_window ||
        batch.history_orders_window->from_msc > window->from_msc ||
        batch.history_orders_window->to_msc < window->to_msc)
        return Evidence::inconsistent;
    const bool returning = binding->filling == 2;
    const auto completion_limit = returning || record.order_first
        ? batch.history_orders_window->to_msc : window->to_msc;
    bool active = false;
    const auto *row = find_order(batch, ticket, active);
    if (!row || (!active && (!(row->known_fields & MT5BRIDGE_ORDER_KNOWN_TIME_DONE) ||
        row->time_done_msc < window->from_msc || row->time_done_msc > completion_limit)))
        return Evidence::inconsistent;
    constexpr auto required = MT5BRIDGE_ORDER_KNOWN_TICKET | MT5BRIDGE_ORDER_KNOWN_STATE |
        MT5BRIDGE_ORDER_KNOWN_VOLUME_INITIAL | MT5BRIDGE_ORDER_KNOWN_VOLUME_CURRENT |
        MT5BRIDGE_ORDER_KNOWN_TYPE | MT5BRIDGE_ORDER_KNOWN_SYMBOL |
        MT5BRIDGE_ORDER_KNOWN_TYPE_FILLING | MT5BRIDGE_ORDER_KNOWN_POSITION_ID |
        MT5BRIDGE_ORDER_KNOWN_TIME_SETUP;
    if ((row->known_fields & required) != required || row->type != binding->side ||
        row->symbol != binding->symbol || row->position_id != position_id ||
        row->type_filling != binding->filling || row->time_setup_msc < window->from_msc ||
        row->time_setup_msc > window->to_msc)
        return Evidence::inconsistent;
    const auto initial = exact_observed_quantity(row->volume_initial, binding->broker_volume);
    if (!initial || initial->managed_logical_units() != binding->logical_volume)
        return Evidence::inconsistent;
    if (returning || record.order_first) {
        const auto end = active ? completion_limit : row->time_done_msc;
        if (end < row->time_setup_msc || (record.order_first && record.order_first->setup_msc &&
            record.order_first->setup_msc != row->time_setup_msc))
            return Evidence::inconsistent;
        bool anchor_seen = false;
        std::size_t repeated = 0;
        for (const auto &deal : batch.history_deals) {
            if (deal.order_ticket != ticket)
                continue;
            if (!(deal.known_fields & MT5BRIDGE_DEAL_KNOWN_TIME) ||
                deal.time_msc < row->time_setup_msc || deal.time_msc > end)
                return Evidence::inconsistent;
            if (record.order_first && (!executed || deal.time_msc < record.order_first->time_msc ||
                (deal.time_msc == record.order_first->time_msc && deal.ticket < record.deal_anchor())))
                return Evidence::inconsistent;
            if (record.order_first && !record.order_first->witnesses.empty()) {
                const auto &seen = record.order_first->witnesses;
                const auto it = std::lower_bound(seen.begin(), seen.end(), deal.ticket,
                    [](const auto &item, auto ticket_id) { return item.ticket < ticket_id; });
                if (it != seen.end() && it->ticket == deal.ticket) {
                    const auto amount = exact_observed_quantity(deal.volume, binding->broker_volume);
                    if (!amount || it->position != deal.position_id || it->time_msc != deal.time_msc ||
                        it->nanolots != amount->managed_logical_units())
                        return Evidence::inconsistent;
                    ++repeated;
                }
            }
            if (deal.ticket != record.deal_anchor())
                continue;
            anchor_seen = true;
            if (!record.order_first && deal.time_msc > window->to_msc)
                return Evidence::inconsistent;
            if (record.order_first) {
                const auto amount = exact_observed_quantity(deal.volume, binding->broker_volume);
                if (deal.position_id != record.order_first->position ||
                    deal.time_msc != record.order_first->time_msc || !amount ||
                    amount->managed_logical_units() != record.order_first->nanolots)
                    return Evidence::inconsistent;
            }
        }
        if (record.order_first && ((executed && !anchor_seen) ||
            repeated != record.order_first->witnesses.size()))
            return Evidence::inconsistent;
        if (record.order_first && !executed)
            return !position_id && !active && (row->state == 2 || row->state == 6) &&
                   row->volume_current == row->volume_initial
                ? Evidence::cancelled : Evidence::inconsistent;
    }
    // A durable terminal partial is justified by a cancelled remainder. A later
    // FILLED image is contradictory, not a new wait for the missing deals.
    if (record.remainder_final && (active || row->state != 2))
        return Evidence::inconsistent;
    if (!active && row->state == 4 && row->volume_current == 0) {
        if (executed == binding->logical_volume)
            return Evidence::filled;
        return record.order_first ? Evidence::inconsistent : Evidence::awaiting_deals;
    }
    if (binding->filling == 0 || executed == binding->logical_volume)
        return Evidence::inconsistent;
    const auto rest = exact_observed_quantity(row->volume_current, binding->broker_volume);
    if (!rest || rest->managed_logical_units() != binding->logical_volume - executed)
        return Evidence::inconsistent;
    if (active && row->state == 3 && returning)
        return Evidence::active;
    return !active && row->state == 2 ? Evidence::cancelled : Evidence::inconsistent;
}

namespace {

/// \brief A complete image must explain both the volume and every order on the isolated symbol.
bool check_inventory(const ObservationBatch &batch, const TypedManagedOpenBinding &original,
                     ManagedPositionTarget &target, std::uint64_t live_order, bool historical) {
    if (!observes(batch.observed_domains, ObservationDomain::active_orders) ||
        !observes(batch.observed_domains, ObservationDomain::positions))
        return false;
    constexpr auto order_fields = MT5BRIDGE_ORDER_KNOWN_TICKET | MT5BRIDGE_ORDER_KNOWN_SYMBOL |
                                  MT5BRIDGE_ORDER_KNOWN_POSITION_ID;
    for (const auto &order : batch.active_orders) {
        if ((order.known_fields & order_fields) != order_fields || !order.ticket ||
            (order.ticket != live_order && ((target.identifier && order.position_id == target.identifier) ||
                                            (!historical && order.symbol == original.symbol))))
            return false;
    }
    constexpr auto fields = MT5BRIDGE_POSITION_KNOWN_IDENTIFIER | MT5BRIDGE_POSITION_KNOWN_TICKET |
        MT5BRIDGE_POSITION_KNOWN_SYMBOL | MT5BRIDGE_POSITION_KNOWN_VOLUME | MT5BRIDGE_POSITION_KNOWN_TYPE;
    target.ticket = 0;
    for (const auto &position : batch.positions) {
        if ((position.known_fields & fields) != fields || !position.identifier || !position.ticket)
            return false;
        if (position.identifier != target.identifier && (historical || position.symbol != original.symbol))
            continue;
        const auto qty = exact_observed_quantity(position.volume, original.broker_volume);
        if (!qty || qty->managed_logical_units() != target.remaining || target.ticket ||
            position.identifier != target.identifier || position.type != original.side ||
            position.symbol != original.symbol)
            return false;
        target.ticket = position.ticket;
    }
    return (target.remaining != 0) == (target.ticket != 0);
}

} // namespace

bool isolated_open_evidence(const OperationRecord &record, const ObservationBatch &batch,
                            std::uint64_t position_id, std::uint64_t executed) {
    const auto binding = decode_typed_managed_open_binding(record.request_payload);
    if (!binding || binding->close || binding->cancel || !has_tickets(record))
        return false;
    const auto order = record.reconciliation_bindings.front().broker_ticket;
    std::set<std::uint64_t> seen;
    std::uint64_t remaining = executed;
    for (const auto &deal : batch.history_deals) {
        if (deal.position_id != position_id && deal.order_ticket != order)
            continue;
        constexpr auto fields = kManagedOpeningRequiredDealFields | MT5BRIDGE_DEAL_KNOWN_SYMBOL;
        const auto amount = exact_observed_quantity(deal.volume, binding->broker_volume);
        if ((deal.known_fields & fields) != fields || !seen.insert(deal.ticket).second ||
            deal.position_id != position_id || deal.order_ticket != order || deal.entry != 0 ||
            deal.type != binding->side || deal.symbol != binding->symbol || !amount ||
            amount->managed_logical_units() > remaining)
            return false;
        remaining -= amount->managed_logical_units();
    }
    ManagedPositionTarget target{};
    target.identifier = position_id;
    target.remaining = executed;
    return !remaining && seen.count(record.deal_anchor()) &&
           check_inventory(batch, *binding, target, binding->filling == 2 ? order : 0, false);
}

std::optional<OpeningObservation> observe_opening_order(
    const OperationRecord &record, const ObservationBatch &batch,
    std::int64_t observed_through, OpeningRead purpose) {
    if (!record.order_first || !record.valid() || batch.account != record.key.account ||
        !observes(batch.observed_domains, ObservationDomain::history_deals) ||
        !batch.history_deals_window || !batch.history_orders_window ||
        batch.history_deals_window->from_msc != batch.history_orders_window->from_msc ||
        batch.history_deals_window->to_msc != batch.history_orders_window->to_msc)
        return std::nullopt;
    const auto intent = decode_typed_managed_open_binding(record.request_payload);
    if (!intent || intent->key != record.key || intent->close || intent->cancel ||
        intent->quantity_domain != ManagedQuantityDomain::nanolots ||
        intent->logical_volume != record.reconciliation_descriptor->requested_volume)
        return std::nullopt;
    const auto &window = *record.reconciliation_descriptor->predicates.front().history_window;
    const auto order = record.reconciliation_bindings.front().broker_ticket;
    bool active = false;
    const auto *row = find_order(batch, order, active);
    // A deal can precede both the order and the position in separate MT5 reads.
    // Retain its identity even then. Only a complete, fresh batch may prove a fill.
    auto waiting = *record.order_first;
    auto remaining = intent->logical_volume;
    for (const auto &seen : waiting.witnesses)
        remaining -= seen.nanolots;
    bool consistent = true;
    OpeningObservation proof;
    std::uint64_t total = 0;
    for (const auto &deal : batch.history_deals) {
        if (!(deal.known_fields & MT5BRIDGE_DEAL_KNOWN_ORDER_TICKET)) {
            consistent = false;
            continue;
        }
        if (deal.order_ticket != order)
            continue;
        constexpr auto fields = kManagedOpeningRequiredDealFields | MT5BRIDGE_DEAL_KNOWN_SYMBOL;
        const auto amount = exact_observed_quantity(deal.volume, intent->broker_volume);
        if ((deal.known_fields & fields) != fields || !deal.ticket || deal.ticket == order ||
            !deal.position_id || deal.entry != 0 || deal.type != intent->side ||
            deal.symbol != intent->symbol || !amount || deal.time_msc <= 0 ||
            deal.time_msc < window.from_msc ||
            deal.time_msc < batch.history_deals_window->from_msc ||
            deal.time_msc > batch.history_deals_window->to_msc) {
            consistent = false;
            continue;
        }
        const OpeningDealWitness item{deal.ticket, deal.position_id,
                                      amount->managed_logical_units(), deal.time_msc};
        // A broker clock ahead of ours cannot prove a fill yet. It does not
        // make an attributable execution safe to forget on the next poll.
        if (deal.time_msc > observed_through ||
            (row && (row->known_fields & MT5BRIDGE_ORDER_KNOWN_POSITION_ID) &&
             row->position_id && row->position_id != deal.position_id) ||
            (row && (row->known_fields & MT5BRIDGE_ORDER_KNOWN_TIME_SETUP) &&
             deal.time_msc < row->time_setup_msc) ||
            (row && !active && (row->known_fields & MT5BRIDGE_ORDER_KNOWN_TIME_DONE) &&
             row->time_done_msc && deal.time_msc > row->time_done_msc))
            consistent = false;
        auto &seen = waiting.witnesses;
        const auto it = std::lower_bound(seen.begin(), seen.end(), item.ticket,
            [](const auto &witness, auto ticket) { return witness.ticket < ticket; });
        if (it != seen.end() && it->ticket == item.ticket) {
            if (!(*it == item))
                consistent = false;
        } else if (item.nanolots <= remaining && seen.size() < kMaxOpeningWitnesses &&
                   (seen.empty() || seen.front().position == item.position)) {
            seen.insert(it, item);
            remaining -= item.nanolots;
        } else {
            consistent = false;
        }
        if (item.nanolots > intent->logical_volume - total) {
            consistent = false;
            continue;
        }
        total += item.nanolots;
        if (!proof.deal || deal.time_msc < proof.time_msc ||
            (deal.time_msc == proof.time_msc && deal.ticket < proof.deal)) {
            proof.kind = OpeningObservationKind::execution;
            proof.deal = deal.ticket;
            proof.position = deal.position_id;
            proof.nanolots = item.nanolots;
            proof.time_msc = deal.time_msc;
        }
    }
    const auto pending = [&]() -> std::optional<OpeningObservation> {
        if (waiting == *record.order_first)
            return std::nullopt;
        if (waiting.terminal_empty())
            waiting.observing = false;
        return waiting;
    };
    if (waiting.kind == OpeningObservationKind::execution)
        return std::nullopt;
    if (purpose == OpeningRead::witnesses_only || waiting.disputed_zero() ||
        batch.history_deals_window->from_msc > window.from_msc ||
        batch.history_deals_window->to_msc < window.to_msc ||
        !consistent || !row || row->time_setup_msc > observed_through ||
        (active ? row->time_done_msc != 0 : row->time_done_msc > observed_through))
        return pending();
    proof.setup_msc = row->time_setup_msc;
    if (!total) {
        if ((row->state != 2 && row->state != 6) ||
            !waiting.witnesses.empty() ||
            managed_order_evidence(record, batch, 0, 0) != ManagedOrderEvidence::cancelled)
            return std::nullopt;
        ManagedPositionTarget flat{};
        if (!check_inventory(batch, *intent, flat, 0, purpose == OpeningRead::replay_zero))
            return std::nullopt;
        proof.kind = row->state == 2 ? OpeningObservationKind::cancelled : OpeningObservationKind::expired;
        proof.time_msc = row->time_done_msc;
        return proof;
    }
    proof.witnesses = waiting.witnesses;
    auto candidate = record;
    candidate.order_first = proof;
    const auto status = managed_order_evidence(candidate, batch, proof.position, total);
    if (status == ManagedOrderEvidence::inconsistent || status == ManagedOrderEvidence::awaiting_deals ||
        !isolated_open_evidence(candidate, batch, proof.position, total))
        return pending();
    return proof;
}

ManagedOwnership::ManagedOwnership(WindowsFileJournalStore &journal,
                                   const WindowsSingleWriterLease &lease)
    : journal_(journal), lease_(lease), facts_(journal.directory() / "opening_facts"),
      allocations_(journal.directory() / "opening_allocations") {}

bool ManagedOwnership::publish_open(const OperationRecord &record, const ObservationGraph &graph,
                                    std::uint64_t executed) {
    if (!typed_open_source_available(record) || record.key.account != lease_.account() ||
        journal_.directory() != lease_.directory() || !facts_.ready() || !allocations_.ready() ||
        !lease_.held_fencing_token(record.key.account) ||
        !has_tickets(record))
        return false;
    const auto binding = decode_typed_managed_open_binding(record.request_payload);
    const auto &descriptor = *record.reconciliation_descriptor;
    if (!binding || descriptor.predicates.size() != 2 || !descriptor.predicates[1].history_window)
        return false;
    const auto &declared = *descriptor.predicates[1].history_window;
    const auto &volume = binding->broker_volume;
    const auto domain = exact_managed_grid({volume.scale, volume.step_units});
    if (!domain)
        return false;
    const auto step = static_cast<double>(volume.step_units) /
                      static_cast<double>(*mt5bridge::detail::broker_volume_power10(volume.scale));
    const auto order = record.reconciliation_bindings[0].broker_ticket;
    const auto anchor = record.deal_anchor();
    const auto deals = graph.deals_for_order(order);
    const auto first = std::find_if(deals.begin(), deals.end(),
        [anchor](const auto &deal) { return deal.ticket == anchor; });
    if (first == deals.end() || first->position_id == 0)
        return false;
    const auto id = first->position_id;
    const auto direction = binding->side == 0 ? BrokerPositionDirection::buy
                                              : BrokerPositionDirection::sell;
    const ManagedOpeningExecutionRequest source{record.key, OperationKind::open,
                                                  record.result_source_revision, order, id};
    // Validate the entire retained prefix before appending anything. A substituted
    // ticket must not poison the immutable fact store even if totals still match.
    const auto stored = facts_.scan(record.key.account);
    if (!stored.complete())
        return false;
    std::map<std::uint64_t, const ManagedOpeningDealFact *> retained;
    std::size_t unmatched = 0;
    std::uint64_t retained_volume = 0;
    for (const auto &fact : stored.facts) {
        retained.emplace(fact.deal_ticket(), &fact);
        if (fact.operation_key() != record.key)
            continue;
        const auto quantity = fact.quantity().managed_logical_units();
        if (quantity > executed - retained_volume)
            return false;
        retained_volume += quantity;
        ++unmatched;
    }
    if (retained_volume < record.settled_volume)
        return false;
    std::vector<ManagedOpeningDealFact> additions;
    for (const auto &deal : deals) {
        const auto revision = graph.history_deal_first_evidence_revision(deal.ticket);
        const auto window = opening_fact_window(declared, binding->filling == 2 || record.order_first,
                                                deal.time_msc);
        if (deal.entry != 0 || deal.position_id != id || deal.type != binding->side ||
            deal.symbol != binding->symbol || !revision ||
            (!record.order_first && deal.ticket == anchor && deal.time_msc > declared.to_msc) ||
            graph.history_deal_evidence_revision(deal.ticket) !=
                graph.domain_revision(ObservationDomain::history_deals))
            return false;
        const ManagedOpeningDealObservation observed{
            record.key, record.result_source_revision, order, deal.ticket, id,
            deal.known_fields, direction, BrokerDealEntry::in, deal.time_msc,
            deal.volume, step, *domain, revision, graph.instance_id(), revision,
            window.from_msc, window.to_msc};
        const auto fact = ManagedOpeningDealFact::from_observation(source, observed);
        if (!fact)
            return false;
        const auto prior = retained.find(deal.ticket);
        if (prior != retained.end()) {
            if (!prior->second->same_execution_payload(*fact))
                return false;
            --unmatched;
            continue;
        }
        if (!graph.history_deals_covered_at_exact(window, revision))
            return false;
        additions.push_back(*fact);
    }
    if (unmatched)
        return false;
    for (const auto &fact : additions) {
        if (facts_.commit(fact, lease_) != ManagedOpeningFactCommitStatus::committed)
            return false;
#if defined(MT5BRIDGE_LEASE_TEST_HOOKS)
        if (WindowsSingleWriterLeaseTestAccess::after_opening_write)
            WindowsSingleWriterLeaseTestAccess::after_opening_write("fact");
#endif
    }
    ManagedOpeningSourceVerifier verifier(journal_, facts_, graph, *domain, lease_);
    ManagedOpeningAllocationPublisher publisher(verifier, facts_, allocations_, journal_, lease_);
    const ManagedOpeningProvenanceRequest request{record.key, OperationKind::open, record.revision, id};
    using Status = ManagedOpeningAllocationPublicationStatus;
    const auto prepared = publisher.prepare(request);
    if (!prepared.record || (prepared.status != Status::prepared &&
        prepared.status != Status::already_prepared && prepared.status != Status::already_published))
        return false;
#if defined(MT5BRIDGE_LEASE_TEST_HOOKS)
    if (prepared.status == Status::prepared && WindowsSingleWriterLeaseTestAccess::after_opening_write)
        WindowsSingleWriterLeaseTestAccess::after_opening_write("prepare");
#endif
    const auto result = publisher.publish(prepared.record->key, request);
    if (result.status != Status::published && result.status != Status::already_published)
        return false;
#if defined(MT5BRIDGE_LEASE_TEST_HOOKS)
    if (result.status == Status::published && WindowsSingleWriterLeaseTestAccess::after_opening_write)
        WindowsSingleWriterLeaseTestAccess::after_opening_write("publish");
#endif
    ManagedOpeningProvenanceProducer producer(journal_, facts_, allocations_, verifier, lease_);
    const auto current = producer.verify(ManagedOpeningProvenanceSelector{
        ManagedOpeningProvenanceLookupKind::current, record.key, record.result_source_revision, 0, id});
    return current.found() && current.proof->scope() == ManagedOpeningProofScope::current &&
           current.proof->managed_logical_units() == executed &&
           current.proof->frontier_revision() == prepared.record->key.frontier_revision &&
           current.proof->evidence_digest() == prepared.record->evidence_digest;
}

namespace {

/// \brief Returns all broker exits of exactly one target-bound result, ordered by deal ID.
std::optional<std::vector<ManagedExitDeal>> observed_exits(
    const OperationRecord &record, const TypedManagedOpenBinding &binding,
    const ObservationBatch &batch, std::uint64_t executed) {
    if (!binding.close || !has_tickets(record) || !executed || executed > binding.logical_volume)
        return std::nullopt;
    const auto order = record.reconciliation_bindings[0].broker_ticket;
    const auto anchor = record.reconciliation_bindings[1].broker_ticket;
    std::vector<ManagedExitDeal> exits;
    std::uint64_t total = 0;
    bool anchored = false;
    for (const auto &deal : batch.history_deals) {
        if (deal.order_ticket != order)
            continue;
        constexpr auto fields = kManagedOpeningRequiredDealFields | MT5BRIDGE_DEAL_KNOWN_SYMBOL;
        const auto quantity = exact_observed_quantity(deal.volume, binding.broker_volume);
        if (!quantity || (deal.known_fields & fields) != fields || deal.entry != 1 ||
            deal.position_id != binding.close->identifier || deal.symbol != binding.symbol ||
            deal.type != binding.side || quantity->managed_logical_units() > executed - total)
            return std::nullopt;
        anchored |= deal.ticket == anchor;
        total += quantity->managed_logical_units();
        exits.push_back({deal.ticket, quantity->managed_logical_units(), deal.time_msc});
    }
    if (!anchored || total != executed)
        return std::nullopt;
    std::sort(exits.begin(), exits.end(), [](const auto &a, const auto &b) { return a.ticket < b.ticket; });
    return exits;
}

} // namespace

std::optional<ManagedPositionTarget> ManagedOwnership::inspect(
    const std::vector<OperationRecord> &records, const ObservationBatch &batch, bool historical) const {
    if (records.empty() || !lease_.held_fencing_token(batch.account) ||
        batch.account != records.front().key.account ||
        !observes(batch.observed_domains, ObservationDomain::history_deals) ||
        !observes(batch.observed_domains, ObservationDomain::active_orders) ||
        !observes(batch.observed_domains, ObservationDomain::positions) ||
        !batch.history_deals_window)
        return std::nullopt;
    const auto &opening = records.front();
    const auto original = decode_typed_managed_open_binding(opening.request_payload);
    if (!original || original->close || !typed_open_source_available(opening) ||
        !has_tickets(opening) || !opening.settled_volume || opening.key.operation_id != 1 ||
        original->source_directory != journal_.directory().u8string())
        return std::nullopt;

    const auto scanned = allocations_.scan(batch.account, journal_, facts_);
    if (!scanned.complete())
        return std::nullopt;
    const ManagedOpeningAllocationEntry *entry = nullptr;
    for (const auto &candidate : scanned.records) {
        if (candidate.key.operation_key != opening.key)
            continue;
        if (candidate.cumulative_managed_logical_units > opening.settled_volume)
            return std::nullopt;
        if (candidate.cumulative_managed_logical_units == opening.settled_volume) {
            if (entry)
                return std::nullopt;
            entry = &candidate;
        }
    }
    if (!entry || entry->key.operation_revision != opening.result_source_revision ||
        entry->order_ticket != opening.reconciliation_bindings[0].broker_ticket ||
        entry->quantity_scale != original->broker_volume.scale ||
        entry->broker_step_units != original->broker_volume.step_units)
        return std::nullopt;
    for (const auto &other : scanned.records) {
        if (other.key.operation_key != opening.key &&
            (other.position_identifier == entry->position_identifier ||
             other.order_ticket == entry->order_ticket))
            return std::nullopt;
    }
    std::set<std::uint64_t> consumed;
    for (const auto &reference : entry->fact_references) {
        const auto fact = facts_.load(batch.account, reference.deal_ticket);
        if (!fact.found() || fact.fact->operation_key() != opening.key ||
            !consumed.insert(reference.deal_ticket).second)
            return std::nullopt;
        const auto found = std::find_if(batch.history_deals.begin(), batch.history_deals.end(),
            [&reference](const auto &row) { return row.ticket == reference.deal_ticket; });
        constexpr auto fields = kManagedOpeningRequiredDealFields | MT5BRIDGE_DEAL_KNOWN_SYMBOL;
        if (found == batch.history_deals.end() || (found->known_fields & fields) != fields ||
            found->entry != 0 ||
            found->position_id != entry->position_identifier || found->type != original->side ||
            found->symbol != original->symbol || found->time_msc != fact.fact->deal_time_msc() ||
            found->order_ticket != entry->order_ticket ||
            !matches_managed_opening_quantity(found->volume, fact.fact->quantity()))
            return std::nullopt;
    }
    if (!consumed.count(opening.deal_anchor()))
        return std::nullopt;
    if (managed_order_evidence(opening, batch, entry->position_identifier, opening.settled_volume) ==
            ManagedOrderEvidence::inconsistent)
        return std::nullopt;
    ManagedPositionTarget target{entry->position_identifier, 0, opening.result_source_revision,
                                 entry->key.frontier_revision, entry->evidence_digest,
                                 opening.settled_volume};
    std::set<std::uint64_t> orders{entry->order_ticket};
    for (std::size_t i = 1; i < records.size(); ++i) {
        const auto &record = records[i];
        const auto binding = decode_typed_managed_open_binding(record.request_payload);
        if (binding && binding->cancel) {
            const auto &parent = records[i - 1];
            if (record.key.operation_id != i + 1 || record.key != binding->key ||
                !matches_return_source(*binding, parent) ||
                target.identifier != binding->cancel->identifier ||
                (record.operation_state != OperationState::cancelled &&
                 record.operation_state != OperationState::rejected) ||
                (record.operation_state == OperationState::cancelled && !parent.remainder_final))
                return std::nullopt;
            continue;
        }
        if (record.key.trade_id != opening.key.trade_id || record.key.account != batch.account ||
            record.key.operation_id != i + 1 || !binding || !binding->close ||
            binding->symbol != original->symbol || binding->side != 1 - original->side ||
            binding->broker_volume.scale != original->broker_volume.scale ||
            binding->broker_volume.step_units != original->broker_volume.step_units ||
            binding->account_margin_mode != original->account_margin_mode ||
            binding->account_trade_mode != original->account_trade_mode)
            return std::nullopt;
        target.ticket = binding->close->ticket;
        if (!(target == *binding->close) || binding->logical_volume > target.remaining)
            return std::nullopt;
        if (record.operation_state == OperationState::rejected && !record.result_payload.empty())
            continue;
        const auto exits = observed_exits(record, *binding, batch, record.settled_volume);
        if (!exits || *exits != record.exit_deals ||
            managed_order_evidence(record, batch, target.identifier, record.settled_volume) ==
                ManagedOrderEvidence::inconsistent ||
            !orders.insert(record.reconciliation_bindings[0].broker_ticket).second)
            return std::nullopt;
        for (const auto &exit : *exits)
            if (!consumed.insert(exit.ticket).second)
                return std::nullopt;
        target.remaining -= record.settled_volume;
    }
    for (const auto &deal : batch.history_deals) {
        if ((deal.position_id == target.identifier || orders.count(deal.order_ticket)) &&
            !consumed.erase(deal.ticket))
            return std::nullopt;
    }
    if (!consumed.empty())
        return std::nullopt;

    // REMOVE has no fills of its own. A rejected cancellation can leave
    // exactly the preceding RETURN order active; no other order is allowed.
    const auto &latest = records.back().operation_kind == OperationKind::cancel
        ? records[records.size() - 2] : records.back();
    const auto tail = decode_typed_managed_open_binding(latest.request_payload);
    std::uint64_t live_order = 0;
    if (!historical && tail && tail->filling == 2 && latest.settled_volume) {
        const auto evidence = managed_order_evidence(latest, batch, target.identifier, latest.settled_volume);
        if (evidence == ManagedOrderEvidence::inconsistent)
            return std::nullopt;
        if (evidence == ManagedOrderEvidence::active)
            live_order = latest.reconciliation_bindings.front().broker_ticket;
    }
    if (!check_inventory(batch, *original, target, live_order, historical))
        return std::nullopt;
    return target;
}

std::optional<std::vector<ManagedExitDeal>> ManagedOwnership::prove_exits(
    const OperationRecord &record, const ObservationBatch &batch, std::uint64_t executed) const {
    const auto binding = decode_typed_managed_open_binding(record.request_payload);
    if (!binding || !binding->close || binding->close->remaining < executed)
        return std::nullopt;
    const auto exits = observed_exits(record, *binding, batch, executed);
    const auto all = journal_.scan();
    if (!exits || !all.complete())
        return std::nullopt;
    std::vector<OperationRecord> chain;
    for (const auto &other : all.records) {
        if (other.key.account == record.key.account && other.key.trade_id == record.key.trade_id)
            chain.push_back(other);
    }
    std::sort(chain.begin(), chain.end(), [](const auto &a, const auto &b) { return a.key < b.key; });
    if (!chain.empty() && chain.back().request_encoding == RequestPayloadEncoding::typed_managed_cancel) {
        const auto removal = decode_typed_managed_open_binding(chain.back().request_payload);
        if (!removal || !matches_return_source(*removal, record))
            return std::nullopt;
        chain.pop_back();
    }
    if (chain.empty() || chain.back().key != record.key || chain.back().revision != record.revision)
        return std::nullopt;
    auto &candidate = chain.back();
    candidate.exit_deals = *exits;
    candidate.settled_volume = executed;
    const auto target = inspect(chain, batch);
    if (!target || target->remaining != binding->close->remaining - executed)
        return std::nullopt;
    return exits;
}

} // namespace mt5bridge::dispatch
