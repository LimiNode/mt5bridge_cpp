#pragma once

/// \file runtime_entry.hpp
/// \brief Private synchronous access to the DLL's existing interpreter lifecycle.

#include <cstdint>
#include <functional>

namespace mt5bridge::runtime {

/// \brief Current generation under the lifecycle mutex, or zero when not running.
std::uint64_t running_generation();

/// \brief Run internal work under one trade-critical admission for the pinned generation.
/// \param before_gil Optional native checks after admission and before acquiring the GIL.
/// \param work Synchronous internal action; destroy all Python references before returning.
/// \return False for stale generation, denied admission, failed checks or a refused action.
/// \note Do not re-enter the lane or invoke application callbacks from either function.
bool with_trade_runtime(std::uint64_t generation, const std::function<bool()> &work,
                        const std::function<bool()> &before_gil = {});

} // namespace mt5bridge::runtime
