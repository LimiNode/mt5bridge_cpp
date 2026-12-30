/// \file python_market.cpp
/// \brief Structured array conversion and common market read diagnostics under the GIL.

#include "python_market.hpp"

#include <atomic>
#include <cstring>

namespace mt5bridge::market {
using runtime::PyRef;
namespace {
// Written only under interpreter admission. The poller and queue readers
// must see a reset without taking that admission or waiting for the GIL.
std::atomic<uint64_t> connection_epoch{0};
std::atomic<uint32_t> successful_reconnects{0};

/// \brief Finds a named field in a NumPy structured-array dtype.
/// \param array Borrowed structured array.
/// \param name Field name to locate.
/// \param[out] offset Byte offset of the field within an item.
/// \param[out] itemsize Total byte size of one array item.
/// \return True when the dtype contains a valid field description.
bool field_offset(PyObject *array, const char *name, std::size_t *offset,
                  std::size_t *itemsize) {
    PyRef dtype(PyObject_GetAttrString(array, "dtype"));
    PyRef fields(dtype ? PyObject_GetAttrString(dtype.get(), "fields") : nullptr);
    PyRef entry(fields && PyMapping_Check(fields.get())
                    ? PyMapping_GetItemString(fields.get(), name)
                    : nullptr);
    if (!entry || !PyTuple_Check(entry.get()) || PyTuple_Size(entry.get()) < 2) {
        PyErr_Clear();
        return false;
    }
    PyObject *offset_object = PyTuple_GetItem(entry.get(), 1);
    const unsigned long long value = PyLong_AsUnsignedLongLong(offset_object);
    if (PyErr_Occurred()) {
        PyErr_Clear();
        return false;
    }
    PyRef size(PyObject_GetAttrString(dtype.get(), "itemsize"));
    const long long item_value = size ? PyLong_AsLongLong(size.get()) : -1;
    if (item_value <= 0 || value > static_cast<unsigned long long>(item_value))
        return false;
    *offset = static_cast<std::size_t>(value);
    *itemsize = static_cast<std::size_t>(item_value);
    return true;
}

/// \brief Copies a trivially represented field from a structured-array buffer.
/// \tparam T Destination field type.
/// \param view Acquired Python buffer view.
/// \param index Array element index.
/// \param offset Field byte offset within one item.
/// \param itemsize Total byte size of one item.
/// \param[out] value Destination value.
/// \return True when the requested bytes fit within the item.
template <typename T>
bool copy_field(const Py_buffer &view, std::size_t index, std::size_t offset,
                std::size_t itemsize, T *value) {
    const auto *base = static_cast<const unsigned char *>(view.buf) + index * itemsize;
    if (offset + sizeof(T) > itemsize)
        return false;
    std::memcpy(value, base + offset, sizeof(T));
    return true;
}

} // namespace

/// \brief Converts a standard MetaTrader tick NumPy array to POD ticks.
/// \param array Borrowed NumPy structured array.
/// \param[out] output Destination vector replaced with converted ticks.
/// \return True when the array layout is supported and fully converted.
bool copy_ticks_array(PyObject *array, std::vector<Mt5Tick> *output) {
    Py_buffer view{};
    if (PyObject_GetBuffer(array, &view, PyBUF_SIMPLE) != 0)
        return false;
    const Py_ssize_t length = PyObject_Length(array);
    std::size_t itemsize = 0;
    std::size_t time_msc_offset = 0;
    std::size_t time_offset = 0;
    std::size_t bid_offset = 0;
    std::size_t ask_offset = 0;
    std::size_t last_offset = 0;
    std::size_t volume_offset = 0;
    std::size_t volume_real_offset = 0;
    std::size_t flags_offset = 0;
    const bool has_time_msc = field_offset(array, "time_msc", &time_msc_offset, &itemsize);
    const bool has_time = field_offset(array, "time", &time_offset, &itemsize);
    const bool valid = has_time && field_offset(array, "bid", &bid_offset, &itemsize) &&
                       field_offset(array, "ask", &ask_offset, &itemsize) &&
                       field_offset(array, "last", &last_offset, &itemsize) &&
                       field_offset(array, "volume", &volume_offset, &itemsize) &&
                       field_offset(array, "volume_real", &volume_real_offset, &itemsize) &&
                       field_offset(array, "flags", &flags_offset, &itemsize) &&
                       has_time_msc;
    if (!valid || length < 0) {
        PyBuffer_Release(&view);
        return false;
    }
    output->clear();
    output->reserve(static_cast<std::size_t>(length));
    for (Py_ssize_t i = 0; i < length; ++i) {
        Mt5Tick tick{};
        int64_t time = 0;
        if (!copy_field(view, static_cast<std::size_t>(i), time_msc_offset,
                        itemsize, &time) ||
            !copy_field(view, static_cast<std::size_t>(i), bid_offset, itemsize, &tick.bid) ||
            !copy_field(view, static_cast<std::size_t>(i), ask_offset, itemsize, &tick.ask) ||
            !copy_field(view, static_cast<std::size_t>(i), last_offset, itemsize, &tick.last) ||
            !copy_field(view, static_cast<std::size_t>(i), volume_offset, itemsize,
                        &tick.volume) ||
            !copy_field(view, static_cast<std::size_t>(i), volume_real_offset, itemsize,
                        &tick.volume_real) ||
            !copy_field(view, static_cast<std::size_t>(i), flags_offset, itemsize, &tick.flags)) {
            PyBuffer_Release(&view);
            return false;
        }
        tick.time_msc = time;
        output->push_back(tick);
    }
    PyBuffer_Release(&view);
    return true;
}

/// \brief Converts a standard MetaTrader rate NumPy array to POD rates.
/// \param array Borrowed NumPy structured array.
/// \param[out] output Destination vector replaced with converted rates.
/// \return True when the array layout is supported and fully converted.
bool copy_rates_array(PyObject *array, std::vector<Mt5Rate> *output) {
    Py_buffer view{};
    if (PyObject_GetBuffer(array, &view, PyBUF_SIMPLE) != 0)
        return false;
    const Py_ssize_t length = PyObject_Length(array);
    std::size_t itemsize = 0;
    std::size_t time_offset = 0, open_offset = 0, high_offset = 0, low_offset = 0;
    std::size_t close_offset = 0, tick_volume_offset = 0, spread_offset = 0;
    std::size_t real_volume_offset = 0;
    const bool valid = field_offset(array, "time", &time_offset, &itemsize) &&
                       field_offset(array, "open", &open_offset, &itemsize) &&
                       field_offset(array, "high", &high_offset, &itemsize) &&
                       field_offset(array, "low", &low_offset, &itemsize) &&
                       field_offset(array, "close", &close_offset, &itemsize) &&
                       field_offset(array, "tick_volume", &tick_volume_offset, &itemsize) &&
                       field_offset(array, "spread", &spread_offset, &itemsize) &&
                       field_offset(array, "real_volume", &real_volume_offset, &itemsize);
    if (!valid || length < 0) {
        PyBuffer_Release(&view);
        return false;
    }
    output->clear();
    output->reserve(static_cast<std::size_t>(length));
    for (Py_ssize_t i = 0; i < length; ++i) {
        Mt5Rate rate{};
        if (!copy_field(view, static_cast<std::size_t>(i), time_offset, itemsize, &rate.time) ||
            !copy_field(view, static_cast<std::size_t>(i), open_offset, itemsize, &rate.open) ||
            !copy_field(view, static_cast<std::size_t>(i), high_offset, itemsize, &rate.high) ||
            !copy_field(view, static_cast<std::size_t>(i), low_offset, itemsize, &rate.low) ||
            !copy_field(view, static_cast<std::size_t>(i), close_offset, itemsize, &rate.close) ||
            !copy_field(view, static_cast<std::size_t>(i), tick_volume_offset, itemsize,
                        &rate.tick_volume) ||
            !copy_field(view, static_cast<std::size_t>(i), spread_offset, itemsize, &rate.spread) ||
            !copy_field(view, static_cast<std::size_t>(i), real_volume_offset, itemsize,
                        &rate.real_volume)) {
            PyBuffer_Release(&view);
            return false;
        }
        output->push_back(rate);
    }
    PyBuffer_Release(&view);
    return true;
}

/// \brief Resolves zero tick flags to MetaTrader's COPY_TICKS_ALL value.
/// \param mt5 Borrowed MetaTrader5 module.
/// \param requested Caller-provided flags.
/// \return Effective flags passed to the Python API.
int resolve_tick_flags(PyObject *mt5, uint32_t requested) {
    if (requested)
        return static_cast<int>(requested);
    PyRef value(PyObject_GetAttrString(mt5, "COPY_TICKS_ALL"));
    return value ? static_cast<int>(PyLong_AsLong(value.get())) : 0;
}

/// \brief Gets the numeric status reported by the MetaTrader Python module.
/// \param mt5 Borrowed MetaTrader5 module.
/// \return MetaTrader status code, or zero when the diagnostic is unavailable.
int mt5_last_error_code(PyObject *mt5) {
    // A raised call did not produce a result; last_error may still describe
    // the previous call. Never invoke Python with an exception pending.
    if (PyErr_Occurred()) {
        PyErr_Clear();
        return 0;
    }
    PyRef result(PyObject_CallMethod(mt5, "last_error", nullptr));
    if (!result) {
        PyErr_Clear();
        return 0;
    }
    if (!PyTuple_Check(result.get()) || PyTuple_Size(result.get()) != 2)
        return 0;
    PyObject *code = PyTuple_GetItem(result.get(), 0);
    if (!PyLong_CheckExact(code))
        return 0;
    const long value = PyLong_AsLong(code);
    if (PyErr_Occurred()) {
        PyErr_Clear();
        return 0;
    }
    return static_cast<int>(value);
}

/// \brief Tests whether an MT5 status can be retried for an idempotent history read.
/// \param code MetaTrader Python API status code.
/// \return True for history-not-found, IPC, and timeout conditions.
bool is_transient_read_error(int code) {
    return code == 0 || is_partial_read_error(code);
}

/// \brief Tests whether returned data must be treated as a recoverable partial page.
/// \param code MetaTrader Python API status code.
/// \return True when the result carries a recognized timeout or IPC error.
bool is_partial_read_error(int code) {
    return code == -4 || code == 4403 || is_ipc_error(code);
}

/// \brief Tests whether an MT5 status requires terminal reinitialization before retrying.
/// \param code MetaTrader Python API status code.
/// \return True for IPC transport failures.
bool is_ipc_error(int code) { return code <= -10000 && code >= -10005; }

uint64_t terminal_epoch() { return connection_epoch.load(); }
uint32_t terminal_reconnects() { return successful_reconnects.load(); }

/// \brief Reinitializes the MetaTrader Python module after an IPC failure.
/// \param mt5 Borrowed MetaTrader5 module.
/// \return True when the terminal reconnects successfully.
bool reinitialize_terminal(PyObject *mt5) {
    ++connection_epoch;
    PyRef shutdown(PyObject_CallMethod(mt5, "shutdown", nullptr));
    if (!shutdown) {
        PyErr_Clear();
        return false;
    }
    PyRef initialize(PyObject_CallMethod(mt5, "initialize", nullptr));
    const int initialized = initialize ? PyObject_IsTrue(initialize.get()) : 0;
    if (initialized <= 0) {
        PyErr_Clear();
        return false;
    }
    ++successful_reconnects;
    return true;
}

} // namespace mt5bridge::market
