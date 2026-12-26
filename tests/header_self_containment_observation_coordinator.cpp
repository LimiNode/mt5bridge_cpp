/// \file header_self_containment_observation_coordinator.cpp
/// \brief The pure coordinator must not require a complete Client definition.

#include <mt5bridge/reconciliation/observation_coordinator.hpp>

#include <type_traits>

namespace mt5bridge {
class Client;
}

namespace {
/// \brief Test an include boundary without relying on loader macros.
template<class T, class = void>
struct Complete : std::false_type {};

/// \brief A complete type has an object size.
template<class T>
struct Complete<T, std::void_t<decltype(sizeof(T))>> : std::true_type {};

static_assert(!Complete<mt5bridge::Client>::value);
static_assert(Complete<mt5bridge::ObservationCoordinator>::value);
} // namespace
