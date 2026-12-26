/// \file header_self_containment_reconciliation_coordinator.cpp
/// \brief Compiles the reconciliation coordinator header as a standalone translation unit.

#include <mt5bridge/reconciliation/coordinator.hpp>

#include <type_traits>

static_assert(std::is_constructible_v<mt5bridge::ClientObservationProvider, mt5bridge::Client &>);

extern "C" int mt5bridge_probe_reconciliation_coordinator_header() {
    return 0;
}
