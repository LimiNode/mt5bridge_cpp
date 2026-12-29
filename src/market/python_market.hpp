#pragma once

/// \file python_market.hpp
/// \brief Shared GIL-bound field conversion and MT5 read error classification.

#include "runtime/python_ref.hpp"

#include <mt5bridge/market.h>

#include <vector>

namespace mt5bridge::market {

/// \brief Copy an entire structured array into DLL-owned tick storage.
bool copy_ticks_array(PyObject *array, std::vector<Mt5Tick> *output);
/// \brief Copy an entire structured array into DLL-owned rate storage.
bool copy_rates_array(PyObject *array, std::vector<Mt5Rate> *output);
/// \brief Resolve the default mask using the attached module.
int resolve_tick_flags(PyObject *mt5, uint32_t requested);
/// \brief Read the most recent numeric Python error before another call replaces it.
int mt5_last_error_code(PyObject *mt5);
/// \brief Retryable failure without a page.
bool is_transient_read_error(int code);
/// \brief A page accompanied by this status is not proof of completeness.
bool is_partial_read_error(int code);
/// \brief Connection errors only, not a missing symbol.
bool is_ipc_error(int code);
/// \brief Shared terminal resets, including a failed restart after shutdown.
uint64_t terminal_epoch();
/// \brief Successful reconnect count, sampled relative to source creation.
uint32_t terminal_reconnects();
/// \brief Attempt to reconnect within the current admission.
bool reinitialize_terminal(PyObject *mt5);

} // namespace mt5bridge::market
