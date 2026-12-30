#pragma once

/// \file python_tick_head.hpp
/// \brief Corroborate an observed tick against the terminal, never synthesize one.

#include <mt5bridge/market/ticks.h>
#include "runtime/python_fields.hpp"
#include "python_market.hpp"

#include <optional>

namespace mt5bridge::market {

/// \brief Copy one exact Python tick under the caller's admission and GIL.
/// \note Absent or malformed heads cannot attest to freshness of an otherwise valid page.
inline std::optional<Mt5Tick> python_tick_head(PyObject *module, const char *symbol) {
    using namespace mt5bridge::runtime;
    PyRef row(PyObject_CallMethod(module, "symbol_info_tick", "s", symbol));
    if (mt5_last_error_code(module) != 1)
        return {};
    uint64_t time = 0, flags = 0;
    Mt5Tick tick{};
    if (!row || row.get() == Py_None ||
        !exact_unsigned(trade_field(row.get(), "time_msc").get(), time) ||
        !time || time > static_cast<uint64_t>(INT64_MAX) ||
        !exact_finite(trade_field(row.get(), "bid").get(), tick.bid) ||
        !exact_finite(trade_field(row.get(), "ask").get(), tick.ask) ||
        !exact_finite(trade_field(row.get(), "last").get(), tick.last) ||
        !exact_unsigned(trade_field(row.get(), "volume").get(), tick.volume) ||
        !exact_finite(trade_field(row.get(), "volume_real").get(), tick.volume_real) ||
        !exact_unsigned(trade_field(row.get(), "flags").get(), flags) || flags > UINT32_MAX) {
        PyErr_Clear();
        return {};
    }
    tick.time_msc = static_cast<int64_t>(time);
    tick.flags = static_cast<uint32_t>(flags);
    return tick;
}

} // namespace mt5bridge::market
