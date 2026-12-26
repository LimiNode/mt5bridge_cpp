/// \file header_self_containment_client_observation_provider.cpp
/// \brief The optional adapter compiles without a prior umbrella include.

#include <mt5bridge/reconciliation/client_observation_provider.hpp>

#include <type_traits>

static_assert(std::is_base_of_v<mt5bridge::ObservationProvider, mt5bridge::ClientObservationProvider>);
