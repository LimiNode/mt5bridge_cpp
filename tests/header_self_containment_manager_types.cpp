/// \file header_self_containment_manager_types.cpp
/// \brief The SDK value types do not rely on the client, loader or Python.

#include <mt5bridge/trade/manager_types.hpp>

#include <type_traits>

static_assert(!std::is_convertible_v<mt5bridge::sdk::TradeId, mt5bridge::sdk::OperationId>);
static_assert(!std::is_convertible_v<mt5bridge::sdk::CommandId, mt5bridge::sdk::TradeId>);
static_assert(!std::is_convertible_v<std::uint64_t, mt5bridge::sdk::LotQuantity>);
static_assert(!std::is_constructible_v<mt5bridge::sdk::LotQuantity, double>);
static_assert(std::is_aggregate_v<mt5bridge::DealPolicy>);
