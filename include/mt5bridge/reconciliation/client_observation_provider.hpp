#pragma once

/// \file reconciliation/client_observation_provider.hpp
/// \brief Typed Client adapter for observation collection.

#include "observation_coordinator.hpp"
#include <mt5bridge/client.hpp>

#include <stdexcept>

namespace mt5bridge {

/// \class ClientObservationProvider
/// \brief Adapts typed `Client` observations to the coordinator provider seam.
class ClientObservationProvider final : public ObservationProvider {
public:
    /// \brief Binds the provider to a caller-owned client.
    /// \param client Initialized client used for typed observation calls.
    explicit ClientObservationProvider(Client &client) : client_(client) {}

    /// \brief Collects account-wide active and optional bounded history evidence.
    /// \param request Domains and windows to query.
    /// \return Batch whose account identity came from `Client::account_info()`.
    ObservationBatch collect(const ObservationCollectionRequest &request) override {
        if (!request.valid())
            throw std::invalid_argument("invalid observation collection window");

        ObservationBatch batch;
        const auto account_before = make_account_key(client_.account_info());
        if (!account_before.valid())
            throw std::runtime_error("account identity unavailable before observation");
        batch.account = account_before;
        if (request.observe_active_orders) {
            batch.observed_domains = batch.observed_domains |
                                     ObservationDomain::active_orders;
            batch.active_orders = client_.orders();
        }
        if (request.history_orders_window) {
            batch.observed_domains = batch.observed_domains |
                                     ObservationDomain::history_orders;
            batch.history_orders_window = request.history_orders_window;
            Mt5HistoryOrdersRequest query{};
            query.from_msc = request.history_orders_window->from_msc;
            query.to_msc = request.history_orders_window->to_msc;
            batch.history_orders = client_.history_orders(query);
        }
        const auto collect_positions = [&] {
            if (!request.observe_positions)
                return;
            batch.observed_domains = batch.observed_domains |
                                     ObservationDomain::positions;
            batch.positions = client_.positions();
        };
        const auto collect_history_deals = [&] {
            if (!request.history_deals_window)
                return;
            batch.observed_domains = batch.observed_domains |
                                     ObservationDomain::history_deals;
            batch.history_deals_window = request.history_deals_window;
            Mt5HistoryDealsRequest query{};
            query.from_msc = request.history_deals_window->from_msc;
            query.to_msc = request.history_deals_window->to_msc;
            batch.history_deals = client_.history_deals(query);
        };
        const auto collection_order =
            request.position_history_order == PositionHistoryOrder::unspecified
                ? PositionHistoryOrder::positions_before_history_deals
                : request.position_history_order;
        if (collection_order ==
            PositionHistoryOrder::history_deals_before_positions) {
            collect_history_deals();
            collect_positions();
        } else {
            collect_positions();
            collect_history_deals();
        }
        if (request.observe_positions && request.history_deals_window)
            batch.position_history_order = collection_order;
        const auto account_after = make_account_key(client_.account_info());
        if (!account_after.valid())
            throw std::runtime_error("account identity unavailable after observation");
        if (account_after != account_before)
            throw std::runtime_error("account changed during observation collection");
        return batch;
    }

private:
    Client &client_;
};

} // namespace mt5bridge
