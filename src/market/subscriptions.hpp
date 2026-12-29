#pragma once

/// \file subscriptions.hpp
/// \brief Registry teardown hooks, both requiring the runtime lifecycle lock.

#include <thread>

namespace mt5bridge::market {

/// \brief Wake the poller after closing admission. Join outside the lifecycle lock.
std::thread detach_poller();
/// \brief Forget logical cursors and physical sources without recycling handle IDs.
void clear_subscriptions();

} // namespace mt5bridge::market
