#pragma once

/// \file manager_api.hpp
/// \brief Coordinates manager admission with the process-wide interpreter lifecycle.

namespace mt5bridge::bridge {

/// \brief Called under the runtime lifecycle lock. Never waits for Python or workers.
void allow_managers(bool enabled);

/// \brief Called after closing admission and releasing the lifecycle lock, before finalization.
void drain_managers();

/// \brief Shares the existing thread-local C error channel.
void manager_error(const char *message);

} // namespace mt5bridge::bridge
