#pragma once

/// \file managed_quantity.hpp
/// \brief Checked conversion between immutable managed units and the broker grid.

#include "managed_opening_quantity_contract.hpp"

#include <mt5bridge/dispatch/managed_broker_volume_mapping.hpp>

#include <limits>
#include <optional>

namespace mt5bridge::dispatch {

/// \brief One lot is a billion logical units in domain 2, regardless of SYMBOL_VOLUME_STEP.
constexpr std::uint64_t kNanolotsPerLot = 1000000000;

/// \brief Maps the broker grid into B2's checked integer-units-per-step contract.
inline std::optional<ManagedOpeningQuantityDomain> exact_managed_grid(
    const BrokerVolumeNormalization &normalization) {
    if (!normalization.valid() || normalization.scale > 9)
        return std::nullopt;
    const auto factor = *mt5bridge::detail::broker_volume_power10(9 - normalization.scale);
    if (normalization.step_units > (std::numeric_limits<std::uint64_t>::max)() / factor)
        return std::nullopt;
    return ManagedOpeningQuantityDomain{normalization.scale, normalization.step_units,
                                         normalization.step_units * factor};
}

/// \brief Rejects any fractional broker step and any scale conversion with a remainder.
inline std::optional<BrokerVolume> managed_broker_volume(
    ManagedQuantityDomain domain, std::uint64_t units, const BrokerVolumeNormalization &grid) {
    if (domain == ManagedQuantityDomain::whole_lots)
        return map_managed_logical_units_to_broker_volume(units, grid);
    const auto exact = exact_managed_grid(grid);
    if (domain != ManagedQuantityDomain::nanolots || !exact || !units ||
        units % exact->managed_logical_units_per_step)
        return std::nullopt;
    const auto steps = units / exact->managed_logical_units_per_step;
    return BrokerVolume{steps * grid.step_units, grid.scale, grid.step_units};
}

/// \brief Converts each individual broker observation before summation, using the saved step.
inline std::optional<ManagedOpeningQuantity> exact_observed_quantity(
    double raw, const BrokerVolume &binding) {
    const auto domain = exact_managed_grid({binding.scale, binding.step_units});
    if (!domain)
        return std::nullopt;
    const auto scale = *mt5bridge::detail::broker_volume_power10(binding.scale);
    const auto step = static_cast<double>(binding.step_units) / static_cast<double>(scale);
    return derive_managed_opening_quantity(raw, step, *domain);
}

/// \brief Verifies a canonical amount survives the actual binary64 mapping uniquely.
inline bool exact_broker_round_trip(const BrokerVolume &volume) {
    if (!volume.valid())
        return false;
    const auto scale = *mt5bridge::detail::broker_volume_power10(volume.scale);
    const auto quantity = exact_observed_quantity(
        static_cast<double>(volume.units) / static_cast<double>(scale), volume);
    return quantity && quantity->broker_units() == volume.units;
}

} // namespace mt5bridge::dispatch
