/// \file mt5_bridge.cpp
/// \brief DLL lifecycle, trade observation and legacy control-plane entry points.

#include <mt5bridge/abi.h>
#include <mt5bridge/trade.h>
#include "manager_api.hpp"
#include "market/subscriptions.hpp"
#include "runtime/call_admission.hpp"
#include "runtime/python_fields.hpp"
#include "trade/managed_open_capability_collector.hpp"
#include "trade/observation_buffers.hpp"
#include "trade/python_dispatch_transport.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <chrono>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
using namespace mt5bridge::runtime;

bool g_initialized = false;
bool g_owns_interpreter = false;
PyThreadState *g_main_thread_state = nullptr;
std::thread::id g_owner_thread;


/// \brief Converts common MetaTrader Python containers to JSON-compatible values.
/// \param value Borrowed Python value to inspect.
/// \return A new reference to a compatible value, or nullptr on failure.
PyObject *json_compatible(PyObject *value) {
    // MetaTrader returns namedtuples and NumPy arrays. Convert those two
    // common containers before handing the value to the standard JSON module.
    PyRef asdict(PyObject_GetAttrString(value, "_asdict"));
    if (asdict && PyCallable_Check(asdict.get())) {
        return PyObject_CallObject(asdict.get(), nullptr);
    }
    PyErr_Clear();

    PyRef tolist(PyObject_GetAttrString(value, "tolist"));
    if (tolist && PyCallable_Check(tolist.get())) {
        return PyObject_CallObject(tolist.get(), nullptr);
    }
    PyErr_Clear();
    Py_INCREF(value);
    return value;
}

/// \brief Reads a required UTF-8 string from a Python dictionary.
/// \param dict Borrowed request dictionary.
/// \param key Required field name.
/// \param[out] value Receives a borrowed UTF-8 pointer.
/// \return True when the field exists and is a valid Python string.
bool read_string(PyObject *dict, const char *key, const char **value) {
    PyObject *item = PyDict_GetItemString(dict, key);
    if (!item || !PyUnicode_Check(item)) {
        set_error(key);
        g_last_error += " must be a string";
        return false;
    }
    *value = PyUnicode_AsUTF8(item);
    if (!*value) {
        set_python_error();
        return false;
    }
    return true;
}

/// \brief Reads a required non-negative int from a Python dictionary.
/// \param dict Borrowed request dictionary.
/// \param key Required field name.
/// \param[out] value Receives the converted integer.
/// \return True when the field is present and in range.
bool read_int(PyObject *dict, const char *key, int *value) {
    PyObject *item = PyDict_GetItemString(dict, key);
    if (!item || !PyLong_Check(item)) {
        set_error(key);
        g_last_error += " must be an integer";
        return false;
    }
    const long number = PyLong_AsLong(item);
    if (PyErr_Occurred() || number < 0 || number > std::numeric_limits<int>::max()) {
        set_error("integer argument is out of range");
        PyErr_Clear();
        return false;
    }
    *value = static_cast<int>(number);
    return true;
}

/// \brief Reads a required floating-point value from a Python dictionary.
/// \param dict Borrowed request dictionary.
/// \param key Required field name.
/// \param[out] value Receives the converted number.
/// \return True when the field is numeric and conversion succeeds.
bool read_double(PyObject *dict, const char *key, double *value) {
    PyObject *item = PyDict_GetItemString(dict, key);
    if (!item || (!PyFloat_Check(item) && !PyLong_Check(item))) {
        set_error(key);
        g_last_error += " must be a number";
        return false;
    }
    *value = PyFloat_AsDouble(item);
    if (PyErr_Occurred()) {
        set_python_error();
        return false;
    }
    return true;
}

/// \brief Tests whether a trade record contains a non-None field.
/// \param object Borrowed Python trade record.
/// \param name Field name.
/// \return True when the field is present and carries a value.
bool trade_has_field(PyObject *object, const char *name) {
    PyRef field(trade_field(object, name));
    if (!field) {
        PyErr_Clear();
        return false;
    }
    return field.get() != Py_None;
}

/// \brief Reads an optional or required signed integer field from a trade record.
/// \param object Borrowed Python trade record.
/// \param name Field name.
/// \param[out] value Destination value.
/// \param required Whether absence or an invalid value is an error.
/// \return True when the field was copied or was optional and absent.
bool trade_int64(PyObject *object, const char *name, int64_t *value, bool required) {
    PyRef field(trade_field(object, name));
    if (!field) {
        PyErr_Clear();
        if (required) {
            set_error(name);
            g_last_error += " is required";
        }
        return !required;
    }
    if (field.get() == Py_None) {
        if (required) {
            set_error(name);
            g_last_error += " is required";
        }
        return !required;
    }
    if (!PyLong_Check(field.get())) {
        PyErr_Clear();
        set_error(name);
        g_last_error += " must be an integer";
        return false;
    }
    const long long converted = PyLong_AsLongLong(field.get());
    if (PyErr_Occurred()) {
        set_python_error();
        return false;
    }
    *value = static_cast<int64_t>(converted);
    return true;
}

/// \brief Reads an optional or required non-negative 64-bit integer field.
/// \param object Borrowed Python trade record.
/// \param name Field name.
/// \param[out] value Destination value.
/// \param required Whether absence or an invalid value is an error.
/// \return True when the field was copied or was optional and absent.
bool trade_uint64(PyObject *object, const char *name, uint64_t *value, bool required) {
    PyRef field(trade_field(object, name));
    if (!field) {
        PyErr_Clear();
        if (required) {
            set_error(name);
            g_last_error += " is required";
        }
        return !required;
    }
    if (field.get() == Py_None || !PyLong_Check(field.get())) {
        if (required) {
            set_error(name);
            g_last_error += field.get() == Py_None ? " is required" : " must be an integer";
        }
        PyErr_Clear();
        return !required;
    }
    if (!mt5bridge::runtime::unsigned_value(field.get(), *value)) {
        set_python_error();
        return false;
    }
    return true;
}

/// \brief Reads a signed 32-bit field with range validation.
/// \param object Borrowed Python trade record.
/// \param name Field name.
/// \param[out] value Destination value.
/// \param required Whether absence is an error.
/// \return True when the field was copied or was optional and absent.
bool trade_int32(PyObject *object, const char *name, int32_t *value, bool required) {
    int64_t converted = 0;
    if (!trade_int64(object, name, &converted, required))
        return false;
    if (converted < std::numeric_limits<int32_t>::min() ||
        converted > std::numeric_limits<int32_t>::max()) {
        set_error(name);
        g_last_error += " is out of range";
        return false;
    }
    *value = static_cast<int32_t>(converted);
    return true;
}

/// \brief Reads an unsigned 32-bit field with range validation.
/// \param object Borrowed Python trade record.
/// \param name Field name.
/// \param[out] value Destination value.
/// \param required Whether absence is an error.
/// \return True when the field was copied or was optional and absent.
bool trade_uint32(PyObject *object, const char *name, uint32_t *value, bool required) {
    int64_t converted = 0;
    if (!trade_int64(object, name, &converted, required))
        return false;
    if (converted < 0 || converted > std::numeric_limits<uint32_t>::max()) {
        set_error(name);
        g_last_error += " is out of range";
        return false;
    }
    *value = static_cast<uint32_t>(converted);
    return true;
}

/// \brief Reads an optional or required floating-point field from a trade record.
/// \param object Borrowed Python trade record.
/// \param name Field name.
/// \param[out] value Destination value.
/// \param required Whether absence or an invalid value is an error.
/// \return True when the field was copied or was optional and absent.
bool trade_double(PyObject *object, const char *name, double *value, bool required) {
    PyRef field(trade_field(object, name));
    if (!field) {
        PyErr_Clear();
        if (required) {
            set_error(name);
            g_last_error += " is required";
        }
        return !required;
    }
    if (field.get() == Py_None) {
        if (required) {
            set_error(name);
            g_last_error += " is required";
        }
        return !required;
    }
    if (!PyFloat_Check(field.get()) && !PyLong_Check(field.get())) {
        PyErr_Clear();
        set_error(name);
        g_last_error += " must be a number";
        return false;
    }
    if (!mt5bridge::runtime::numeric_value(field.get(), *value)) {
        set_python_error();
        return false;
    }
    return true;
}

/// \brief Reads an optional boolean field from a trade record.
/// \param object Borrowed Python trade record.
/// \param name Field name.
/// \param[out] value Destination byte value.
/// \return True when the field was copied or absent.
bool trade_bool(PyObject *object, const char *name, uint8_t *value) {
    PyRef field(trade_field(object, name));
    if (!field) {
        PyErr_Clear();
        return true;
    }
    if (field.get() == Py_None)
        return true;
    const int converted = PyObject_IsTrue(field.get());
    if (converted < 0) {
        set_python_error();
        return false;
    }
    *value = converted != 0 ? 1u : 0u;
    return true;
}

/// \brief Copies an optional UTF-8 field into a fixed-size ABI text slot.
/// \param object Borrowed Python trade record.
/// \param name Field name.
/// \param[out] destination Fixed-size destination buffer.
/// \param capacity Destination capacity in bytes.
/// \return True when copied, absent, or empty; false on type/length errors.
bool trade_text(PyObject *object, const char *name, char *destination, std::size_t capacity,
                bool required = false) {
    destination[0] = '\0';
    PyRef field(trade_field(object, name));
    if (!field) {
        PyErr_Clear();
        if (required) {
            set_error(name);
            g_last_error += " is required";
        }
        return !required;
    }
    if (field.get() == Py_None) {
        if (required) {
            set_error(name);
            g_last_error += " is required";
        }
        return !required;
    }
    if (!PyUnicode_Check(field.get())) {
        set_error(name);
        g_last_error += " must be a string";
        PyErr_Clear();
        return false;
    }
    const char *text = PyUnicode_AsUTF8(field.get());
    if (!text) {
        set_python_error();
        return false;
    }
    const std::size_t length = std::strlen(text);
    if (length >= capacity) {
        set_error(name);
        g_last_error += " is too long";
        return false;
    }
    std::memcpy(destination, text, length + 1);
    return true;
}

/// \brief Sets a borrowed UTF-8 string in a Python dictionary.
/// \param dictionary Destination dictionary.
/// \param name Key name.
/// \param value Optional UTF-8 value.
/// \return True when the key was inserted or omitted.
bool set_trade_text(PyObject *dictionary, const char *name, const char *value) {
    if (!value)
        return true;
    PyRef text(PyUnicode_FromString(value));
    return text && PyDict_SetItemString(dictionary, name, text.get()) == 0;
}

/// \brief Sets an unsigned integer request field in a Python dictionary.
/// \param dictionary Destination dictionary.
/// \param name Key name.
/// \param value Integer value.
/// \return True when the key was inserted.
bool set_trade_uint(PyObject *dictionary, const char *name, uint64_t value) {
    PyRef integer(PyLong_FromUnsignedLongLong(value));
    return integer && PyDict_SetItemString(dictionary, name, integer.get()) == 0;
}

/// \brief Sets a signed integer request field in a Python dictionary.
/// \param dictionary Destination dictionary.
/// \param name Key name.
/// \param value Integer value.
/// \return True when the key was inserted.
bool set_trade_int(PyObject *dictionary, const char *name, int64_t value) {
    PyRef integer(PyLong_FromLongLong(value));
    return integer && PyDict_SetItemString(dictionary, name, integer.get()) == 0;
}

/// \brief Sets a floating-point request field in a Python dictionary.
/// \param dictionary Destination dictionary.
/// \param name Key name.
/// \param value Floating-point value.
/// \return True when the key was inserted.
bool set_trade_double(PyObject *dictionary, const char *name, double value) {
    PyRef number(PyFloat_FromDouble(value));
    return number && PyDict_SetItemString(dictionary, name, number.get()) == 0;
}

/// \brief Converts a plain-C order-check request into an MT5 Python mapping.
/// \param request Borrowed ABI request.
/// \return Owned Python dictionary, or nullptr on allocation failure.
PyRef make_order_check_request(const Mt5OrderCheckRequest *request) {
    PyRef dictionary(PyDict_New());
    if (!dictionary)
        return PyRef();
    const bool valid = set_trade_text(dictionary.get(), "symbol", request->symbol_utf8) &&
        set_trade_text(dictionary.get(), "comment", request->comment_utf8) &&
        set_trade_uint(dictionary.get(), "magic", request->magic) &&
        set_trade_uint(dictionary.get(), "order", request->order) &&
        set_trade_uint(dictionary.get(), "position", request->position) &&
        set_trade_uint(dictionary.get(), "position_by", request->position_by) &&
        set_trade_double(dictionary.get(), "volume", request->volume) &&
        set_trade_double(dictionary.get(), "price", request->price) &&
        set_trade_double(dictionary.get(), "stoplimit", request->stoplimit) &&
        set_trade_double(dictionary.get(), "sl", request->sl) &&
        set_trade_double(dictionary.get(), "tp", request->tp) &&
        set_trade_int(dictionary.get(), "expiration", request->expiration) &&
        set_trade_uint(dictionary.get(), "action", request->action) &&
        set_trade_uint(dictionary.get(), "type", request->type) &&
        set_trade_uint(dictionary.get(), "type_filling", request->type_filling) &&
        set_trade_uint(dictionary.get(), "type_time", request->type_time) &&
        set_trade_uint(dictionary.get(), "deviation", request->deviation);
    if (!valid)
        return PyRef();
    return dictionary;
}

/// \brief Copies an account_info() result into the stable account POD.
/// \param object Borrowed namedtuple or mapping returned by MetaTrader5.
/// \param[out] info Destination snapshot.
/// \return True when the required identity fields and all supplied values fit.
bool copy_account_info(PyObject *object, Mt5AccountInfo *info) {
    if (!object || object == Py_None || !info) {
        set_error("MetaTrader5 account_info returned no snapshot");
        return false;
    }
    Mt5AccountInfo converted{};
    if (!trade_text(object, "server", converted.server, sizeof(converted.server), true) ||
        !trade_text(object, "currency", converted.currency, sizeof(converted.currency), true)) {
        return false;
    }
    int64_t login = 0;
    if (!trade_int64(object, "login", &login, true) || login < 0) {
        set_error("login must be a non-negative integer");
        return false;
    }
    converted.login = static_cast<uint64_t>(login);
    if (!trade_int32(object, "margin_mode", &converted.margin_mode, true) ||
        !trade_int32(object, "trade_mode", &converted.trade_mode, true) ||
        !trade_int32(object, "leverage", &converted.leverage, false) ||
        !trade_bool(object, "trade_allowed", &converted.trade_allowed) ||
        !trade_bool(object, "trade_expert", &converted.trade_expert) ||
        !trade_bool(object, "fifo_close", &converted.fifo_close) ||
        !trade_bool(object, "hedge_allowed", &converted.hedge_allowed) ||
        !trade_double(object, "balance", &converted.balance, true) ||
        !trade_double(object, "equity", &converted.equity, true)) {
        return false;
    }
    uint64_t known_fields = 0;
    if (trade_has_field(object, "server"))
        known_fields |= MT5BRIDGE_ACCOUNT_KNOWN_SERVER;
    if (trade_has_field(object, "currency"))
        known_fields |= MT5BRIDGE_ACCOUNT_KNOWN_CURRENCY;
    if (trade_has_field(object, "login"))
        known_fields |= MT5BRIDGE_ACCOUNT_KNOWN_LOGIN;
    if (trade_has_field(object, "margin_mode"))
        known_fields |= MT5BRIDGE_ACCOUNT_KNOWN_MARGIN_MODE;
    if (trade_has_field(object, "trade_mode"))
        known_fields |= MT5BRIDGE_ACCOUNT_KNOWN_TRADE_MODE;
    if (trade_has_field(object, "leverage"))
        known_fields |= MT5BRIDGE_ACCOUNT_KNOWN_LEVERAGE;
    if (trade_has_field(object, "trade_allowed"))
        known_fields |= MT5BRIDGE_ACCOUNT_KNOWN_TRADE_ALLOWED;
    if (trade_has_field(object, "trade_expert"))
        known_fields |= MT5BRIDGE_ACCOUNT_KNOWN_TRADE_EXPERT;
    if (trade_has_field(object, "fifo_close"))
        known_fields |= MT5BRIDGE_ACCOUNT_KNOWN_FIFO_CLOSE;
    if (trade_has_field(object, "hedge_allowed"))
        known_fields |= MT5BRIDGE_ACCOUNT_KNOWN_HEDGE_ALLOWED;
    if (trade_has_field(object, "balance"))
        known_fields |= MT5BRIDGE_ACCOUNT_KNOWN_BALANCE;
    if (trade_has_field(object, "equity"))
        known_fields |= MT5BRIDGE_ACCOUNT_KNOWN_EQUITY;
    converted.known_fields = known_fields;
    *info = converted;
    return true;
}

/// \brief Copies a symbol_info() result into the stable capability POD.
/// \param object Borrowed namedtuple or mapping returned by MetaTrader5.
/// \param mt5 Borrowed MetaTrader5 module used for capability constants.
/// \param[out] capabilities Destination snapshot.
/// \return True when the symbol record is valid and fits the ABI fields.
bool copy_symbol_capabilities(PyObject *object, PyObject *mt5,
                              Mt5SymbolCapabilities *capabilities) {
    if (!object || object == Py_None || !mt5 || !capabilities) {
        set_error("MetaTrader5 symbol_info returned no snapshot");
        return false;
    }
    Mt5SymbolCapabilities converted{};
    if (!trade_text(object, "name", converted.symbol, sizeof(converted.symbol), true) ||
        !trade_uint32(object, "trade_mode", &converted.trade_mode, true) ||
        !trade_uint32(object, "trade_exemode", &converted.trade_exemode, true) ||
        !trade_uint32(object, "order_mode", &converted.order_mode, true) ||
        !trade_uint32(object, "filling_mode", &converted.filling_mode, false) ||
        !trade_uint32(object, "expiration_mode", &converted.expiration_mode, false) ||
        !trade_uint32(object, "order_gtc_mode", &converted.order_gtc_mode, false) ||
        !trade_int32(object, "trade_stops_level", &converted.trade_stops_level, false) ||
        !trade_int32(object, "trade_freeze_level", &converted.trade_freeze_level, false) ||
        !trade_uint32(object, "visible", &converted.visible, false) ||
        !trade_uint32(object, "select", &converted.selected, false) ||
        !trade_double(object, "volume_min", &converted.volume_min, false) ||
        !trade_double(object, "volume_max", &converted.volume_max, false) ||
        !trade_double(object, "volume_step", &converted.volume_step, false) ||
        !trade_double(object, "volume_limit", &converted.volume_limit, false) ||
        !trade_double(object, "trade_tick_size", &converted.trade_tick_size, false) ||
        !trade_double(object, "point", &converted.point, false)) {
        return false;
    }
    PyRef closeby(PyObject_GetAttrString(mt5, "SYMBOL_ORDER_CLOSEBY"));
    if (closeby) {
        const long long flag = PyLong_AsLongLong(closeby.get());
        if (PyErr_Occurred() || flag < 0 ||
            static_cast<unsigned long long>(flag) > std::numeric_limits<uint32_t>::max()) {
            if (PyErr_Occurred())
                set_python_error();
            else
                set_error("SYMBOL_ORDER_CLOSEBY is out of range");
            return false;
        }
        converted.closeby_allowed =
            (converted.order_mode & static_cast<uint32_t>(flag)) != 0 ? 1u : 0u;
    } else {
        PyErr_Clear();
        // SYMBOL_ORDER_CLOSEBY is 64 in the current MT5 API.  Keep the
        // fallback local so fake/minimal modules can still expose capabilities.
        converted.closeby_allowed = (converted.order_mode & 64u) != 0 ? 1u : 0u;
    }
    uint64_t known_fields = MT5BRIDGE_SYMBOL_KNOWN_TRADE_MODE |
                            MT5BRIDGE_SYMBOL_KNOWN_ORDER_MODE |
                            MT5BRIDGE_SYMBOL_KNOWN_TRADE_EXEMODE;
    if (trade_has_field(object, "filling_mode"))
        known_fields |= MT5BRIDGE_SYMBOL_KNOWN_FILLING_MODE;
    if (trade_has_field(object, "expiration_mode"))
        known_fields |= MT5BRIDGE_SYMBOL_KNOWN_EXPIRATION_MODE;
    if (trade_has_field(object, "order_gtc_mode"))
        known_fields |= MT5BRIDGE_SYMBOL_KNOWN_ORDER_GTC_MODE;
    if (trade_has_field(object, "trade_stops_level"))
        known_fields |= MT5BRIDGE_SYMBOL_KNOWN_STOPS_LEVEL;
    if (trade_has_field(object, "trade_freeze_level"))
        known_fields |= MT5BRIDGE_SYMBOL_KNOWN_FREEZE_LEVEL;
    if (trade_has_field(object, "visible"))
        known_fields |= MT5BRIDGE_SYMBOL_KNOWN_VISIBLE;
    if (trade_has_field(object, "select"))
        known_fields |= MT5BRIDGE_SYMBOL_KNOWN_SELECTED;
    if (trade_has_field(object, "volume_min") && trade_has_field(object, "volume_max") &&
        trade_has_field(object, "volume_step") && trade_has_field(object, "volume_limit"))
        known_fields |= MT5BRIDGE_SYMBOL_KNOWN_VOLUME_LIMITS;
    if (trade_has_field(object, "trade_tick_size"))
        known_fields |= MT5BRIDGE_SYMBOL_KNOWN_TICK_SIZE;
    if (trade_has_field(object, "point"))
        known_fields |= MT5BRIDGE_SYMBOL_KNOWN_POINT;
    known_fields |= MT5BRIDGE_SYMBOL_KNOWN_CLOSEBY;
    converted.known_fields = known_fields;
    *capabilities = converted;
    return true;
}

/// \brief Copies an order_check() result into the stable result POD.
/// \param object Borrowed namedtuple or mapping returned by MetaTrader5.
/// \param[out] result Destination result structure.
/// \return True when the retcode and supplied numeric fields are valid.
bool copy_order_check_result(PyObject *object, Mt5OrderCheckResult *result) {
    if (!object || object == Py_None || !result) {
        set_error("MetaTrader5 order_check returned no result");
        return false;
    }
    Mt5OrderCheckResult converted{};
    // MqlTradeCheckResult has a fixed documented shape.  Do not turn a
    // malformed or truncated backend record into a successful result with
    // indistinguishable zero/default fields; callers must see the failure.
    if (!trade_uint32(object, "retcode", &converted.retcode, true) ||
        !trade_double(object, "balance", &converted.balance, true) ||
        !trade_double(object, "equity", &converted.equity, true) ||
        !trade_double(object, "profit", &converted.profit, true) ||
        !trade_double(object, "margin", &converted.margin, true) ||
        !trade_double(object, "margin_free", &converted.margin_free, true) ||
        !trade_double(object, "margin_level", &converted.margin_level, true) ||
        !trade_text(object, "comment", converted.comment, sizeof(converted.comment), true)) {
        return false;
    }
    *result = converted;
    return true;
}

/// \brief Converts a Python seconds or millisecond timestamp to Unix milliseconds.
/// \param object Borrowed trade record.
/// \param msc_name Preferred millisecond field.
/// \param seconds_name Fallback seconds field.
/// \param[out] value Destination timestamp.
/// \param required Whether the timestamp must be present.
/// \return True when the timestamp was copied or was optional and absent.
bool trade_time_msc(PyObject *object, const char *msc_name, const char *seconds_name,
                    int64_t *value, bool required) {
    if (trade_has_field(object, msc_name))
        return trade_int64(object, msc_name, value, required);
    int64_t seconds = 0;
    if (!trade_int64(object, seconds_name, &seconds, required))
        return false;
    if (!trade_has_field(object, seconds_name))
        return true;
    if (seconds > std::numeric_limits<int64_t>::max() / 1000 ||
        seconds < std::numeric_limits<int64_t>::min() / 1000) {
        set_error(seconds_name);
        g_last_error += " timestamp is out of range";
        return false;
    }
    *value = seconds * 1000;
    return true;
}

/// \brief Copies the common MT5 order/history-order record shape.
/// \param object Borrowed namedtuple or mapping returned by MetaTrader5.
/// \param[out] snapshot Destination order snapshot.
/// \return True when required graph fields are valid.
bool copy_order_snapshot(PyObject *object, Mt5OrderSnapshot *snapshot) {
    if (!object || object == Py_None || !snapshot) {
        set_error("MetaTrader5 order snapshot is required");
        return false;
    }
    Mt5OrderSnapshot converted{};
    if (!trade_uint64(object, "ticket", &converted.ticket, true) ||
        !trade_uint64(object, "position_id", &converted.position_id, true) ||
        !trade_uint64(object, "position_by_id", &converted.position_by_id, true) ||
        !trade_uint64(object, "magic", &converted.magic, true) ||
        !trade_uint32(object, "type", &converted.type, true) ||
        !trade_uint32(object, "state", &converted.state, true) ||
        !trade_uint32(object, "reason", &converted.reason, true) ||
        !trade_uint32(object, "type_time", &converted.type_time, true) ||
        !trade_uint32(object, "type_filling", &converted.type_filling, true) ||
        !trade_double(object, "volume_initial", &converted.volume_initial, true) ||
        !trade_double(object, "volume_current", &converted.volume_current, true) ||
        !trade_double(object, "price_open", &converted.price_open, true) ||
        !trade_double(object, "price_current", &converted.price_current, true) ||
        !trade_double(object, "price_stoplimit", &converted.price_stoplimit, true) ||
        !trade_double(object, "sl", &converted.sl, true) ||
        !trade_double(object, "tp", &converted.tp, true) ||
        !trade_time_msc(object, "time_setup_msc", "time_setup", &converted.time_setup_msc, true) ||
        !trade_time_msc(object, "time_done_msc", "time_done", &converted.time_done_msc, true) ||
        !trade_time_msc(object, "time_expiration_msc", "time_expiration",
                        &converted.time_expiration_msc, true) ||
        !trade_text(object, "symbol", converted.symbol, sizeof(converted.symbol), true) ||
        !trade_text(object, "comment", converted.comment, sizeof(converted.comment), true) ||
        !trade_text(object, "external_id", converted.external_id,
                    sizeof(converted.external_id), false)) {
        return false;
    }
    if (trade_has_field(object, "ticket")) converted.known_fields |= MT5BRIDGE_ORDER_KNOWN_TICKET;
    if (trade_has_field(object, "position_id")) converted.known_fields |= MT5BRIDGE_ORDER_KNOWN_POSITION_ID;
    if (trade_has_field(object, "position_by_id")) converted.known_fields |= MT5BRIDGE_ORDER_KNOWN_POSITION_BY_ID;
    if (trade_has_field(object, "magic")) converted.known_fields |= MT5BRIDGE_ORDER_KNOWN_MAGIC;
    if (trade_has_field(object, "type")) converted.known_fields |= MT5BRIDGE_ORDER_KNOWN_TYPE;
    if (trade_has_field(object, "state")) converted.known_fields |= MT5BRIDGE_ORDER_KNOWN_STATE;
    if (trade_has_field(object, "reason")) converted.known_fields |= MT5BRIDGE_ORDER_KNOWN_REASON;
    if (trade_has_field(object, "type_time")) converted.known_fields |= MT5BRIDGE_ORDER_KNOWN_TYPE_TIME;
    if (trade_has_field(object, "type_filling")) converted.known_fields |= MT5BRIDGE_ORDER_KNOWN_TYPE_FILLING;
    if (trade_has_field(object, "volume_initial")) converted.known_fields |= MT5BRIDGE_ORDER_KNOWN_VOLUME_INITIAL;
    if (trade_has_field(object, "volume_current")) converted.known_fields |= MT5BRIDGE_ORDER_KNOWN_VOLUME_CURRENT;
    if (trade_has_field(object, "price_open")) converted.known_fields |= MT5BRIDGE_ORDER_KNOWN_PRICE_OPEN;
    if (trade_has_field(object, "price_current")) converted.known_fields |= MT5BRIDGE_ORDER_KNOWN_PRICE_CURRENT;
    if (trade_has_field(object, "price_stoplimit")) converted.known_fields |= MT5BRIDGE_ORDER_KNOWN_PRICE_STOPLIMIT;
    if (trade_has_field(object, "sl")) converted.known_fields |= MT5BRIDGE_ORDER_KNOWN_SL;
    if (trade_has_field(object, "tp")) converted.known_fields |= MT5BRIDGE_ORDER_KNOWN_TP;
    if (trade_has_field(object, "time_setup") || trade_has_field(object, "time_setup_msc")) converted.known_fields |= MT5BRIDGE_ORDER_KNOWN_TIME_SETUP;
    if (trade_has_field(object, "time_done") || trade_has_field(object, "time_done_msc")) converted.known_fields |= MT5BRIDGE_ORDER_KNOWN_TIME_DONE;
    if (trade_has_field(object, "time_expiration") || trade_has_field(object, "time_expiration_msc")) converted.known_fields |= MT5BRIDGE_ORDER_KNOWN_TIME_EXPIRATION;
    if (trade_has_field(object, "symbol")) converted.known_fields |= MT5BRIDGE_ORDER_KNOWN_SYMBOL;
    if (trade_has_field(object, "comment")) converted.known_fields |= MT5BRIDGE_ORDER_KNOWN_COMMENT;
    if (trade_has_field(object, "external_id")) converted.known_fields |= MT5BRIDGE_ORDER_KNOWN_EXTERNAL_ID;
    *snapshot = converted;
    return true;
}

/// \brief Copies an MT5 position record into its stable POD snapshot.
/// \param object Borrowed namedtuple or mapping returned by MetaTrader5.
/// \param[out] snapshot Destination position snapshot.
/// \return True when required graph fields are valid.
bool copy_position_snapshot(PyObject *object, Mt5PositionSnapshot *snapshot) {
    if (!object || object == Py_None || !snapshot) {
        set_error("MetaTrader5 position snapshot is required");
        return false;
    }
    Mt5PositionSnapshot converted{};
    if (!trade_uint64(object, "ticket", &converted.ticket, true) ||
        !trade_uint64(object, "identifier", &converted.identifier, true) ||
        !trade_uint64(object, "magic", &converted.magic, true) ||
        !trade_uint32(object, "type", &converted.type, true) ||
        !trade_uint32(object, "reason", &converted.reason, true) ||
        !trade_double(object, "volume", &converted.volume, true) ||
        !trade_double(object, "price_open", &converted.price_open, true) ||
        !trade_double(object, "price_current", &converted.price_current, true) ||
        !trade_double(object, "sl", &converted.sl, true) ||
        !trade_double(object, "tp", &converted.tp, true) ||
        !trade_double(object, "profit", &converted.profit, true) ||
        !trade_double(object, "swap", &converted.swap, true) ||
        !trade_time_msc(object, "time_msc", "time", &converted.time_msc, true) ||
        !trade_time_msc(object, "time_update_msc", "time_update", &converted.time_update_msc, true) ||
        !trade_text(object, "symbol", converted.symbol, sizeof(converted.symbol), true) ||
        !trade_text(object, "comment", converted.comment, sizeof(converted.comment), true) ||
        !trade_text(object, "external_id", converted.external_id,
                    sizeof(converted.external_id), false)) {
        return false;
    }
    if (trade_has_field(object, "ticket")) converted.known_fields |= MT5BRIDGE_POSITION_KNOWN_TICKET;
    if (trade_has_field(object, "identifier")) converted.known_fields |= MT5BRIDGE_POSITION_KNOWN_IDENTIFIER;
    if (trade_has_field(object, "magic")) converted.known_fields |= MT5BRIDGE_POSITION_KNOWN_MAGIC;
    if (trade_has_field(object, "type")) converted.known_fields |= MT5BRIDGE_POSITION_KNOWN_TYPE;
    if (trade_has_field(object, "reason")) converted.known_fields |= MT5BRIDGE_POSITION_KNOWN_REASON;
    if (trade_has_field(object, "volume")) converted.known_fields |= MT5BRIDGE_POSITION_KNOWN_VOLUME;
    if (trade_has_field(object, "price_open")) converted.known_fields |= MT5BRIDGE_POSITION_KNOWN_PRICE_OPEN;
    if (trade_has_field(object, "price_current")) converted.known_fields |= MT5BRIDGE_POSITION_KNOWN_PRICE_CURRENT;
    if (trade_has_field(object, "sl")) converted.known_fields |= MT5BRIDGE_POSITION_KNOWN_SL;
    if (trade_has_field(object, "tp")) converted.known_fields |= MT5BRIDGE_POSITION_KNOWN_TP;
    if (trade_has_field(object, "profit")) converted.known_fields |= MT5BRIDGE_POSITION_KNOWN_PROFIT;
    if (trade_has_field(object, "swap")) converted.known_fields |= MT5BRIDGE_POSITION_KNOWN_SWAP;
    if (trade_has_field(object, "time") || trade_has_field(object, "time_msc")) converted.known_fields |= MT5BRIDGE_POSITION_KNOWN_TIME;
    if (trade_has_field(object, "time_update") || trade_has_field(object, "time_update_msc")) converted.known_fields |= MT5BRIDGE_POSITION_KNOWN_TIME_UPDATE;
    if (trade_has_field(object, "symbol")) converted.known_fields |= MT5BRIDGE_POSITION_KNOWN_SYMBOL;
    if (trade_has_field(object, "comment")) converted.known_fields |= MT5BRIDGE_POSITION_KNOWN_COMMENT;
    if (trade_has_field(object, "external_id")) converted.known_fields |= MT5BRIDGE_POSITION_KNOWN_EXTERNAL_ID;
    *snapshot = converted;
    return true;
}

/// \brief Copies an MT5 deal record into its stable POD snapshot.
/// \param object Borrowed namedtuple or mapping returned by MetaTrader5.
/// \param[out] snapshot Destination deal snapshot.
/// \return True when required graph fields are valid.
bool copy_deal_snapshot(PyObject *object, Mt5DealSnapshot *snapshot) {
    if (!object || object == Py_None || !snapshot) {
        set_error("MetaTrader5 deal snapshot is required");
        return false;
    }
    Mt5DealSnapshot converted{};
    if (!trade_uint64(object, "ticket", &converted.ticket, true) ||
        !trade_uint64(object, "order", &converted.order_ticket, true) ||
        !trade_uint64(object, "position_id", &converted.position_id, true) ||
        !trade_uint64(object, "magic", &converted.magic, true) ||
        !trade_uint32(object, "type", &converted.type, true) ||
        !trade_uint32(object, "entry", &converted.entry, true) ||
        !trade_uint32(object, "reason", &converted.reason, true) ||
        !trade_double(object, "volume", &converted.volume, true) ||
        !trade_double(object, "price", &converted.price, true) ||
        !trade_double(object, "profit", &converted.profit, true) ||
        !trade_double(object, "commission", &converted.commission, true) ||
        !trade_double(object, "swap", &converted.swap, true) ||
        !trade_double(object, "fee", &converted.fee, true) ||
        !trade_time_msc(object, "time_msc", "time", &converted.time_msc, true) ||
        !trade_text(object, "symbol", converted.symbol, sizeof(converted.symbol), true) ||
        !trade_text(object, "comment", converted.comment, sizeof(converted.comment), true) ||
        !trade_text(object, "external_id", converted.external_id,
                    sizeof(converted.external_id), false)) {
        return false;
    }
    if (trade_has_field(object, "ticket")) converted.known_fields |= MT5BRIDGE_DEAL_KNOWN_TICKET;
    if (trade_has_field(object, "order")) converted.known_fields |= MT5BRIDGE_DEAL_KNOWN_ORDER_TICKET;
    if (trade_has_field(object, "position_id")) converted.known_fields |= MT5BRIDGE_DEAL_KNOWN_POSITION_ID;
    if (trade_has_field(object, "magic")) converted.known_fields |= MT5BRIDGE_DEAL_KNOWN_MAGIC;
    if (trade_has_field(object, "type")) converted.known_fields |= MT5BRIDGE_DEAL_KNOWN_TYPE;
    if (trade_has_field(object, "entry")) converted.known_fields |= MT5BRIDGE_DEAL_KNOWN_ENTRY;
    if (trade_has_field(object, "reason")) converted.known_fields |= MT5BRIDGE_DEAL_KNOWN_REASON;
    if (trade_has_field(object, "volume")) converted.known_fields |= MT5BRIDGE_DEAL_KNOWN_VOLUME;
    if (trade_has_field(object, "price")) converted.known_fields |= MT5BRIDGE_DEAL_KNOWN_PRICE;
    if (trade_has_field(object, "profit")) converted.known_fields |= MT5BRIDGE_DEAL_KNOWN_PROFIT;
    if (trade_has_field(object, "commission")) converted.known_fields |= MT5BRIDGE_DEAL_KNOWN_COMMISSION;
    if (trade_has_field(object, "swap")) converted.known_fields |= MT5BRIDGE_DEAL_KNOWN_SWAP;
    if (trade_has_field(object, "fee")) converted.known_fields |= MT5BRIDGE_DEAL_KNOWN_FEE;
    if (trade_has_field(object, "time") || trade_has_field(object, "time_msc")) converted.known_fields |= MT5BRIDGE_DEAL_KNOWN_TIME;
    if (trade_has_field(object, "symbol")) converted.known_fields |= MT5BRIDGE_DEAL_KNOWN_SYMBOL;
    if (trade_has_field(object, "comment")) converted.known_fields |= MT5BRIDGE_DEAL_KNOWN_COMMENT;
    if (trade_has_field(object, "external_id")) converted.known_fields |= MT5BRIDGE_DEAL_KNOWN_EXTERNAL_ID;
    *snapshot = converted;
    return true;
}

/// \brief Builds keyword arguments shared by MT5 trade collection queries.
/// \param kwargs Destination Python dictionary.
/// \param symbol Optional symbol filter.
/// \param group Optional MT5 group mask.
/// \param ticket Optional ticket filter.
/// \return True when all supplied values were inserted.
bool set_trade_query_filters(PyObject *kwargs, const char *symbol, const char *group,
                             uint64_t ticket) {
    auto set_text = [kwargs](const char *name, const char *value) {
        if (!value || !*value)
            return true;
        PyRef text(PyUnicode_FromString(value));
        return text && PyDict_SetItemString(kwargs, name, text.get()) == 0;
    };
    auto set_uint = [kwargs](const char *name, uint64_t value) {
        if (value == 0)
            return true;
        PyRef integer(PyLong_FromUnsignedLongLong(value));
        return integer && PyDict_SetItemString(kwargs, name, integer.get()) == 0;
    };
    return set_text("symbol", symbol) && set_text("group", group) &&
           set_uint("ticket", ticket);
}

/// \brief Calls one MetaTrader trade collection method with typed filters.
/// \param mt5 Borrowed MetaTrader5 module.
/// \param method Collection method name.
/// \param symbol Optional active-query symbol filter.
/// \param group Optional MT5 group mask.
/// \param ticket Optional ticket filter.
/// \param position_id Optional position identifier filter.
/// \param from_msc History start, or zero for active queries.
/// \param to_msc History end, or zero for active queries.
/// \param history True when positional history dates are required.
/// \return Owned Python collection result, or nullptr on failure.
PyRef call_trade_collection(PyObject *mt5, const char *method, const char *symbol,
                            const char *group, uint64_t ticket,
                            int64_t from_msc, int64_t to_msc, bool history) {
    PyRef callable(PyObject_GetAttrString(mt5, method));
    PyRef args(PyTuple_New(history ? 2 : 0));
    PyRef kwargs(PyDict_New());
    if (!callable || !args || !kwargs)
        return PyRef();
    if (history) {
        PyRef from(make_datetime(from_msc));
        PyRef to(make_datetime(to_msc));
        if (!from || !to || PyTuple_SetItem(args.get(), 0, from.release()) != 0 ||
            PyTuple_SetItem(args.get(), 1, to.release()) != 0)
            return PyRef();
    }
    if (!set_trade_query_filters(kwargs.get(), symbol, group, ticket))
        return PyRef();
    return PyRef(PyObject_Call(callable.get(), args.get(), kwargs.get()));
}

/// \brief Copies one Python trade collection into a typed vector.
/// \tparam T Snapshot POD type.
/// \tparam Converter Callable converting one record.
/// \param object Borrowed Python collection result.
/// \param[out] values Destination vector replaced with converted records.
/// \param converter Record converter.
/// \return True when the collection is a sequence, including an empty result.
template <typename T, typename Converter>
bool copy_trade_collection(PyObject *object, std::vector<T> *values, Converter converter) {
    if (!object || !values) {
        set_error("MetaTrader trade collection returned no result");
        return false;
    }
    values->clear();
    if (object == Py_None) {
        set_error("MetaTrader trade collection query failed");
        return false;
    }
    if (!PySequence_Check(object)) {
        set_error("MetaTrader trade collection must be a sequence");
        return false;
    }
    const Py_ssize_t count = PySequence_Size(object);
    if (count < 0) {
        set_python_error();
        return false;
    }
    values->reserve(static_cast<std::size_t>(count));
    for (Py_ssize_t index = 0; index < count; ++index) {
        PyRef item(PySequence_GetItem(object, index));
        T converted{};
        if (!item || !converter(item.get(), &converted)) {
            if (item && PyErr_Occurred())
                set_python_error();
            values->clear();
            return false;
        }
        values->push_back(converted);
    }
    return true;
}

/// \brief Validates the documented mutually-exclusive MT5 active-query selectors.
/// \param symbol Optional symbol selector.
/// \param group Optional group selector.
/// \param ticket Optional ticket selector.
/// \param operation Human-readable operation name for diagnostics.
/// \return True when zero or one native selector is present.
bool valid_active_selector(const char *symbol, const char *group, uint64_t ticket,
                           const char *operation) {
    const unsigned count = (symbol && *symbol ? 1u : 0u) +
                           (group && *group ? 1u : 0u) + (ticket != 0 ? 1u : 0u);
    if (count > 1) {
        set_error(operation);
        g_last_error += " accepts only one of symbol, group, or ticket";
        return false;
    }
    return true;
}

/// \struct HistoryQueryRange
/// \brief Second-aligned superset used for MT5 history selection.
struct HistoryQueryRange {
    int64_t from_msc = 0; ///< Floor-aligned query start in milliseconds.
    int64_t to_msc = 0;   ///< Ceil-aligned query end in milliseconds.
};

/// \brief Expands a millisecond history window to the server's second granularity.
/// \param from_msc Inclusive requested range start in Unix milliseconds.
/// \param to_msc Inclusive requested range end in Unix milliseconds.
/// \param[out] range Second-aligned superset range for the MT5 Python API.
/// \return True when the expanded range is representable as int64 milliseconds.
/// \note The caller must apply the exact millisecond filter after conversion.
bool make_history_query_range(int64_t from_msc, int64_t to_msc,
                              HistoryQueryRange *range) {
    if (!range || from_msc < 0 || to_msc < from_msc) {
        set_error("invalid history time range");
        return false;
    }
    constexpr int64_t kMillisecondsPerSecond = 1000;
    const int64_t from_remainder = from_msc % kMillisecondsPerSecond;
    const int64_t to_remainder = to_msc % kMillisecondsPerSecond;
    int64_t query_to = to_msc;
    if (to_remainder != 0) {
        const int64_t delta = kMillisecondsPerSecond - to_remainder;
        if (to_msc > std::numeric_limits<int64_t>::max() - delta) {
            set_error("history time range exceeds supported timestamp range");
            return false;
        }
        query_to += delta;
    }
    range->from_msc = from_msc - from_remainder;
    range->to_msc = query_to;
    return true;
}

} // namespace

namespace mt5bridge::trade {

ManagedOpenCollectionResult collect_managed_open_capabilities(
    const AccountKey &expected, const std::string &symbol,
    const WindowsSingleWriterLease &lease) {
    using Status = ManagedOpenCollectionStatus;
    ManagedOpenCollectionResult result{Status::lease_lost, std::nullopt};
    if (!expected.valid() || symbol.empty())
        return {Status::invalid_request, std::nullopt};
    const auto token = lease.held_fencing_token(expected);
    if (!token)
        return result;
    const bool held = lease.with_fencing_capability(expected, *token, [&] {
        const auto started = std::chrono::steady_clock::now();
        RuntimeCallAdmission call(RuntimeCallLane::trade_critical);
        if (!call) {
            result.status = Status::runtime_unavailable;
            return;
        }
        GilScope gil(true);
        PyRef mt5(PyImport_ImportModule("MetaTrader5"));
        if (!mt5) {
            PyErr_Clear();
            result.status = Status::python_error;
            return;
        }
        auto read = detail::read_managed_open_capabilities(mt5.get(), expected, symbol);
        result.status = read.status;
        if (!read.data)
            return;
        if (std::chrono::steady_clock::now() - started > ManagedOpenCapabilitySnapshot::lifetime) {
            result.status = Status::stale_observation;
            return;
        }
        if (lease.held_fencing_token(expected) != token) {
            result.status = Status::lease_lost;
            return;
        }
        result.snapshot = ManagedOpenCapabilitySnapshot(
            std::move(*read.data), lease.directory(), *token, call.generation(), started);
    });
    if (!held)
        return {Status::lease_lost, std::nullopt};
    return result;
}

bool managed_open_capabilities_current(const ManagedOpenCapabilitySnapshot &snapshot,
                                       const WindowsSingleWriterLease &lease) {
    if (snapshot.lease_directory_ != lease.directory())
        return false;
    bool current = false;
    const auto account = make_account_key(snapshot.data_.account);
    const bool held = lease.with_fencing_capability(account, snapshot.token_, [&] {
        std::lock_guard<std::mutex> lock(g_mutex);
        current = g_runtime_state == RuntimeState::running &&
                  g_runtime_generation == snapshot.generation_ && snapshot.within_deadlines();
    });
    return held && current;
}

} // namespace mt5bridge::trade

void mt5bridge::bridge::manager_error(const char *message) {
    if (message)
        set_error(message);
    else
        clear_error();
}

extern "C" {

MT5BRIDGE_EXPORT uint32_t mt5bridge_abi_version() { return MT5BRIDGE_ABI_VERSION; }

MT5BRIDGE_EXPORT uint32_t mt5bridge_trade_api_version() {
    return MT5BRIDGE_TRADE_API_VERSION;
}

MT5BRIDGE_API int mt5bridge_account_info(Mt5AccountInfo *info) try {
    clear_error();
    if (!info) {
        set_error("info is required");
        return -1;
    }
    *info = Mt5AccountInfo{};
    RuntimeCallAdmission call(RuntimeCallLane::trade_critical);
    if (!call)
        return -1;
    GilScope gil(true);
    PyRef mt5(PyImport_ImportModule("MetaTrader5"));
    if (!mt5) {
        set_python_error();
        return -1;
    }
    PyRef snapshot(PyObject_CallMethod(mt5.get(), "account_info", nullptr));
    if (!snapshot) {
        set_python_error();
        return -1;
    }
    if (!copy_account_info(snapshot.get(), info))
        return -1;
    return 0;
} catch (...) {
    set_current_exception_error();
    return -1;
}

MT5BRIDGE_API int mt5bridge_symbol_capabilities(
    const Mt5SymbolRequest *request, Mt5SymbolCapabilities *capabilities) try {
    clear_error();
    if (!request || !capabilities || !request->symbol_utf8 || !*request->symbol_utf8) {
        set_error("valid symbol request and capabilities are required");
        return -1;
    }
    *capabilities = Mt5SymbolCapabilities{};
    if (request->reserved != 0) {
        set_error("symbol request reserved fields must be zero");
        return -1;
    }
    RuntimeCallAdmission call(RuntimeCallLane::trade_critical);
    if (!call)
        return -1;
    GilScope gil(true);
    PyRef mt5(PyImport_ImportModule("MetaTrader5"));
    if (!mt5) {
        set_python_error();
        return -1;
    }
    PyRef snapshot(PyObject_CallMethod(mt5.get(), "symbol_info", "s", request->symbol_utf8));
    if (!snapshot) {
        set_python_error();
        return -1;
    }
    return copy_symbol_capabilities(snapshot.get(), mt5.get(), capabilities) ? 0 : -1;
} catch (...) {
    set_current_exception_error();
    return -1;
}

MT5BRIDGE_API int mt5bridge_order_check(const Mt5OrderCheckRequest *request,
                                        Mt5OrderCheckResult *result) try {
    clear_error();
    if (!request || !result) {
        set_error("valid order_check request and result are required");
        return -1;
    }
    *result = Mt5OrderCheckResult{};
    if (request->reserved[0] != 0 || request->reserved[1] != 0 || request->reserved[2] != 0) {
        set_error("order_check reserved fields must be zero");
        return -1;
    }
    if (!std::isfinite(request->volume) || !std::isfinite(request->price) ||
         !std::isfinite(request->stoplimit) || !std::isfinite(request->sl) ||
         !std::isfinite(request->tp)) {
        set_error("valid order_check request and result are required");
        return -1;
    }
    RuntimeCallAdmission call(RuntimeCallLane::trade_critical);
    if (!call)
        return -1;
    GilScope gil(true);
    PyRef mt5(PyImport_ImportModule("MetaTrader5"));
    if (!mt5) {
        set_python_error();
        return -1;
    }
    PyRef request_dict(make_order_check_request(request));
    if (!request_dict) {
        if (PyErr_Occurred())
            set_python_error();
        else
            set_error("failed to build order_check request");
        return -1;
    }
    PyRef checked(PyObject_CallMethod(mt5.get(), "order_check", "O", request_dict.get()));
    if (!checked) {
        set_python_error();
        return -1;
    }
    return copy_order_check_result(checked.get(), result) ? 0 : -1;
} catch (...) {
    set_current_exception_error();
    return -1;
}

MT5BRIDGE_API int mt5bridge_query_orders(const Mt5OrdersRequest *request,
                                         Mt5OrderBuffer **result) try {
    if (result)
        *result = nullptr;
    clear_error();
    if (!request || !result || request->reserved != 0) {
        set_error("valid orders request and result are required");
        return -1;
    }
    if (!valid_active_selector(request->symbol_utf8, request->group_utf8, request->ticket,
                               "orders_get"))
        return -1;
    RuntimeCallAdmission call(RuntimeCallLane::trade_critical);
    if (!call)
        return -1;
    GilScope gil(true);
    PyRef mt5(PyImport_ImportModule("MetaTrader5"));
    if (!mt5) {
        set_python_error();
        return -1;
    }
    PyRef rows(call_trade_collection(mt5.get(), "orders_get", request->symbol_utf8,
                                     request->group_utf8, request->ticket, 0, 0, false));
    if (!rows) {
        if (PyErr_Occurred())
            set_python_error();
        else if (g_last_error.empty())
            set_error("MetaTrader orders_get failed");
        return -1;
    }
    auto buffer = std::make_unique<Mt5OrderBuffer>();
    if (!copy_trade_collection(rows.get(), &buffer->values, copy_order_snapshot))
        return -1;
    *result = buffer.release();
    return 0;
} catch (...) {
    set_current_exception_error();
    return -1;
}

MT5BRIDGE_API const Mt5OrderSnapshot *mt5bridge_order_buffer_data(
    const Mt5OrderBuffer *buffer) {
    return buffer && !buffer->values.empty() ? buffer->values.data() : nullptr;
}

MT5BRIDGE_API size_t mt5bridge_order_buffer_size(const Mt5OrderBuffer *buffer) {
    return buffer ? buffer->values.size() : 0;
}

MT5BRIDGE_API void mt5bridge_order_buffer_free(Mt5OrderBuffer *buffer) { delete buffer; }

MT5BRIDGE_API int mt5bridge_query_positions(const Mt5PositionsRequest *request,
                                            Mt5PositionBuffer **result) try {
    if (result)
        *result = nullptr;
    clear_error();
    if (!request || !result || request->reserved != 0) {
        set_error("valid positions request and result are required");
        return -1;
    }
    if (!valid_active_selector(request->symbol_utf8, request->group_utf8, request->ticket,
                               "positions_get"))
        return -1;
    RuntimeCallAdmission call(RuntimeCallLane::trade_critical);
    if (!call)
        return -1;
    GilScope gil(true);
    PyRef mt5(PyImport_ImportModule("MetaTrader5"));
    if (!mt5) {
        set_python_error();
        return -1;
    }
    PyRef rows(call_trade_collection(mt5.get(), "positions_get", request->symbol_utf8,
                                     request->group_utf8, request->ticket, 0, 0, false));
    if (!rows) {
        if (PyErr_Occurred())
            set_python_error();
        else if (g_last_error.empty())
            set_error("MetaTrader positions_get failed");
        return -1;
    }
    auto buffer = std::make_unique<Mt5PositionBuffer>();
    if (!copy_trade_collection(rows.get(), &buffer->values, copy_position_snapshot))
        return -1;
    if (request->identifier != 0) {
        buffer->values.erase(
            std::remove_if(buffer->values.begin(), buffer->values.end(),
                           [identifier = request->identifier](const Mt5PositionSnapshot &value) {
                               return value.identifier != identifier;
                           }),
            buffer->values.end());
    }
    *result = buffer.release();
    return 0;
} catch (...) {
    set_current_exception_error();
    return -1;
}

MT5BRIDGE_API const Mt5PositionSnapshot *mt5bridge_position_buffer_data(
    const Mt5PositionBuffer *buffer) {
    return buffer && !buffer->values.empty() ? buffer->values.data() : nullptr;
}

MT5BRIDGE_API size_t mt5bridge_position_buffer_size(const Mt5PositionBuffer *buffer) {
    return buffer ? buffer->values.size() : 0;
}

MT5BRIDGE_API void mt5bridge_position_buffer_free(Mt5PositionBuffer *buffer) { delete buffer; }

MT5BRIDGE_API int mt5bridge_query_history_orders(const Mt5HistoryOrdersRequest *request,
                                                 Mt5HistoryOrderBuffer **result) try {
    if (result)
        *result = nullptr;
    clear_error();
    if (!request || !result || request->reserved != 0 || request->from_msc < 0 ||
        request->to_msc < request->from_msc) {
        set_error("valid history orders request and result are required");
        return -1;
    }
    HistoryQueryRange query_range;
    if (!make_history_query_range(request->from_msc, request->to_msc, &query_range))
        return -1;
    RuntimeCallAdmission call(RuntimeCallLane::trade_critical);
    if (!call)
        return -1;
    GilScope gil(true);
    PyRef mt5(PyImport_ImportModule("MetaTrader5"));
    if (!mt5) {
        set_python_error();
        return -1;
    }
    PyRef rows(call_trade_collection(mt5.get(), "history_orders_get", nullptr,
                                     request->group_utf8, 0, query_range.from_msc,
                                     query_range.to_msc, true));
    if (!rows) {
        if (PyErr_Occurred())
            set_python_error();
        else if (g_last_error.empty())
            set_error("MetaTrader history_orders_get failed");
        return -1;
    }
    auto buffer = std::make_unique<Mt5HistoryOrderBuffer>();
    if (!copy_trade_collection(rows.get(), &buffer->values, copy_order_snapshot))
        return -1;
    // MT5 selects history by whole-second completion time; restore the exact
    // inclusive millisecond contract before applying identity predicates.
    buffer->values.erase(
        std::remove_if(buffer->values.begin(), buffer->values.end(),
                       [request](const Mt5HistoryOrderSnapshot &value) {
                           return value.time_done_msc < request->from_msc ||
                                  value.time_done_msc > request->to_msc ||
                                  (request->order_ticket != 0 &&
                                   value.ticket != request->order_ticket) ||
                                  (request->position_id != 0 &&
                                   value.position_id != request->position_id);
                       }),
        buffer->values.end());
    *result = buffer.release();
    return 0;
} catch (...) {
    set_current_exception_error();
    return -1;
}

MT5BRIDGE_API const Mt5HistoryOrderSnapshot *mt5bridge_history_order_buffer_data(
    const Mt5HistoryOrderBuffer *buffer) {
    return buffer && !buffer->values.empty() ? buffer->values.data() : nullptr;
}

MT5BRIDGE_API size_t mt5bridge_history_order_buffer_size(
    const Mt5HistoryOrderBuffer *buffer) {
    return buffer ? buffer->values.size() : 0;
}

MT5BRIDGE_API void mt5bridge_history_order_buffer_free(Mt5HistoryOrderBuffer *buffer) {
    delete buffer;
}

MT5BRIDGE_API int mt5bridge_query_history_deals(const Mt5HistoryDealsRequest *request,
                                                Mt5DealBuffer **result) try {
    if (result)
        *result = nullptr;
    clear_error();
    if (!request || !result || request->reserved != 0 || request->from_msc < 0 ||
        request->to_msc < request->from_msc) {
        set_error("valid history deals request and result are required");
        return -1;
    }
    HistoryQueryRange query_range;
    if (!make_history_query_range(request->from_msc, request->to_msc, &query_range))
        return -1;
    RuntimeCallAdmission call(RuntimeCallLane::trade_critical);
    if (!call)
        return -1;
    GilScope gil(true);
    PyRef mt5(PyImport_ImportModule("MetaTrader5"));
    if (!mt5) {
        set_python_error();
        return -1;
    }
    PyRef rows(call_trade_collection(mt5.get(), "history_deals_get", nullptr,
                                     request->group_utf8, 0, query_range.from_msc,
                                     query_range.to_msc, true));
    if (!rows) {
        if (PyErr_Occurred())
            set_python_error();
        else if (g_last_error.empty())
            set_error("MetaTrader history_deals_get failed");
        return -1;
    }
    auto buffer = std::make_unique<Mt5DealBuffer>();
    if (!copy_trade_collection(rows.get(), &buffer->values, copy_deal_snapshot))
        return -1;
    // MT5 selects history by whole-second timestamps; restore the exact
    // inclusive millisecond contract before applying identity predicates.
    buffer->values.erase(
        std::remove_if(buffer->values.begin(), buffer->values.end(),
                       [request](const Mt5DealSnapshot &value) {
                           return value.time_msc < request->from_msc ||
                                  value.time_msc > request->to_msc ||
                                  (request->deal_ticket != 0 &&
                                   value.ticket != request->deal_ticket) ||
                                  (request->order_ticket != 0 &&
                                   value.order_ticket != request->order_ticket) ||
                                  (request->position_id != 0 &&
                                   value.position_id != request->position_id);
                       }),
        buffer->values.end());
    *result = buffer.release();
    return 0;
} catch (...) {
    set_current_exception_error();
    return -1;
}

MT5BRIDGE_API const Mt5DealSnapshot *mt5bridge_deal_buffer_data(const Mt5DealBuffer *buffer) {
    return buffer && !buffer->values.empty() ? buffer->values.data() : nullptr;
}

MT5BRIDGE_API size_t mt5bridge_deal_buffer_size(const Mt5DealBuffer *buffer) {
    return buffer ? buffer->values.size() : 0;
}

MT5BRIDGE_API void mt5bridge_deal_buffer_free(Mt5DealBuffer *buffer) { delete buffer; }

MT5BRIDGE_API int mt5bridge_initialize(const wchar_t *python_home) try {
    std::lock_guard<std::mutex> lock(g_mutex);
    clear_error();
    if (g_runtime_state == RuntimeState::shutting_down) {
        set_error("bridge is shutting down");
        return -1;
    }
    if (g_initialized)
        return 0;

    // Only the stopped state excludes admitted workers that recheck the
    // runtime generation under g_mutex while holding the interpreter lock.
    std::lock_guard<std::mutex> python_lock(g_python_mutex);
    g_owns_interpreter = !Py_IsInitialized();
    if (g_owns_interpreter) {
        PyConfig config;
        PyConfig_InitPythonConfig(&config);
        PyStatus status = PyConfig_SetString(&config, &config.program_name, L"mt5bridge");
        if (!PyStatus_Exception(status) && python_home)
            status = PyConfig_SetString(&config, &config.home, python_home);
        if (!PyStatus_Exception(status))
            status = Py_InitializeFromConfig(&config);
        if (PyStatus_Exception(status)) {
            set_error(status.err_msg ? status.err_msg : "Py_InitializeFromConfig failed");
            PyConfig_Clear(&config);
            g_owns_interpreter = false;
            return -1;
        }
        PyConfig_Clear(&config);
        g_owner_thread = std::this_thread::get_id();
    }
    if (!Py_IsInitialized()) {
        set_error("Py_Initialize failed");
        g_owns_interpreter = false;
        return -1;
    }

    // Py_Initialize leaves the GIL held on the current (main) thread.  An
    // embedding application, on the other hand, may already own an
    // interpreter but not the GIL, so acquire it explicitly in that case.
    PyGILState_STATE external_gil{};
    const bool acquired_external_gil = !g_owns_interpreter;
    if (acquired_external_gil)
        external_gil = PyGILState_Ensure();
    PyRef mt5(PyImport_ImportModule("MetaTrader5"));
    if (!mt5) {
        set_python_error();
        mt5 = PyRef();
        if (g_owns_interpreter)
            Py_FinalizeEx();
        else
            PyGILState_Release(external_gil);
        g_owns_interpreter = false;
        return -1;
    }
    PyRef result(PyObject_CallMethod(mt5.get(), "initialize", nullptr));
    const int initialized = result ? PyObject_IsTrue(result.get()) : 0;
    if (!result || initialized <= 0) {
        if (!result || initialized < 0)
            set_python_error();
        else
            set_error("MetaTrader5 initialize failed");
        result = PyRef();
        mt5 = PyRef();
        if (g_owns_interpreter)
            Py_FinalizeEx();
        else
            PyGILState_Release(external_gil);
        g_owns_interpreter = false;
        return -1;
    }
    result = PyRef();
    mt5 = PyRef();
    if (g_owns_interpreter)
        g_main_thread_state = PyEval_SaveThread();
    else
        PyGILState_Release(external_gil);
    g_initialized = true;
    g_runtime_state = RuntimeState::running;
    ++g_runtime_generation;
    mt5bridge::bridge::allow_managers(true);
    return 0;
} catch (...) {
    set_current_exception_error();
    return -1;
}

MT5BRIDGE_API int mt5bridge_shutdown() try {
    std::thread poller;
    {
    std::unique_lock<std::mutex> lock(g_mutex);
    clear_error();
    if (g_runtime_state == RuntimeState::shutting_down) {
        set_error("bridge shutdown already in progress");
        return -1;
    }
    if (!g_initialized)
        return 0;

    const bool wrong_owner_thread =
        g_owns_interpreter && std::this_thread::get_id() != g_owner_thread;
    if (wrong_owner_thread) {
        set_error("runtime shutdown requires initialize owner thread");
        return -1;
    }

    mt5bridge::bridge::allow_managers(false);
    g_runtime_state = RuntimeState::shutting_down;
    poller = mt5bridge::market::detach_poller();
    }
    if (poller.joinable())
        poller.join();
    mt5bridge::bridge::drain_managers();
    std::unique_lock<std::mutex> lock(g_mutex);
    // New admissions are rejected by the shutting_down state above.  Waiting
    // on the condition variable releases g_mutex while an admitted call
    // finishes, so its destructor can decrement the in-flight count.
    drain_calls(lock);
    std::unique_lock<std::mutex> python_lock(g_python_mutex);

    int shutdown_status = 0;
    if (g_owns_interpreter) {
        // Restore the thread state saved immediately after Py_Initialize.
        // Finalizing while that state is detached is undefined behaviour.
        PyEval_RestoreThread(g_main_thread_state);
        g_main_thread_state = nullptr;
    }
    PyGILState_STATE external_gil{};
    const bool acquired_external_gil = !g_owns_interpreter;
    if (acquired_external_gil)
        external_gil = PyGILState_Ensure();
    {
        PyRef mt5(PyImport_ImportModule("MetaTrader5"));
        if (mt5) {
            PyRef result(PyObject_CallMethod(mt5.get(), "shutdown", nullptr));
            if (!result) {
                set_python_error();
                shutdown_status = -1;
            }
        } else {
            PyErr_Clear();
        }
    }
    if (g_owns_interpreter) {
        if (Py_FinalizeEx() != 0)
            shutdown_status = -1;
    } else {
        PyGILState_Release(external_gil);
    }
    g_owns_interpreter = false;
    g_initialized = false;
    g_runtime_state = RuntimeState::stopped;
    mt5bridge::market::clear_subscriptions();
    if (shutdown_status != 0 && g_last_error.empty())
        set_error("CPython finalization failed");
    return shutdown_status;
} catch (...) {
    set_current_exception_error();
    return -1;
}

MT5BRIDGE_API int mt5bridge_eval_json(const char *request_json, char **response_json) try {
    if (response_json)
        *response_json = nullptr;
    if (!response_json || !request_json) {
        set_error("request and response_json are required");
        return -1;
    }

    clear_error();
    RuntimeCallAdmission call;
    if (!call)
        return -1;

    GilScope gil(true);
    const int status = [&]() {
        PyRef json_module(PyImport_ImportModule("json"));
        PyRef mt5(PyImport_ImportModule("MetaTrader5"));
        PyRef loads(json_module ? PyObject_GetAttrString(json_module.get(), "loads") : nullptr);
        PyRef dumps(json_module ? PyObject_GetAttrString(json_module.get(), "dumps") : nullptr);
        if (!json_module || !mt5 || !loads || !dumps) {
            set_python_error();
            return -1;
        }

        PyRef request(PyObject_CallFunction(loads.get(), "s", request_json));
        if (!request || !PyDict_Check(request.get())) {
            if (PyErr_Occurred())
                set_python_error();
            else
                set_error("request must be a JSON object");
            return -1;
        }
        const char *method = nullptr;
        if (!read_string(request.get(), "method", &method))
            return -1;

        PyRef result;
        if (std::strcmp(method, "terminal_info") == 0) {
            result = PyRef(PyObject_CallMethod(mt5.get(), "terminal_info", nullptr));
        } else if (std::strcmp(method, "get_m1_bars") == 0) {
            const char *symbol = nullptr;
            int count = 0;
            PyRef timeframe(PyObject_GetAttrString(mt5.get(), "TIMEFRAME_M1"));
            if (!read_string(request.get(), "symbol", &symbol) ||
                !read_int(request.get(), "count", &count) || !timeframe) {
                if (PyErr_Occurred())
                    set_python_error();
            } else {
                result = PyRef(PyObject_CallMethod(mt5.get(), "copy_rates_from_pos", "sOii",
                                                   symbol, timeframe.get(), 0, count));
            }
        } else if (std::strcmp(method, "open_market_buy") == 0) {
            // Stage 1 deliberately exposes no unmanaged side-effecting send.
            // The old convenience method is rejected before touching MT5;
            // durable journal dispatch belongs to the Stage 2 implementation.
            set_error("open_market_buy is disabled until durable trade dispatch is implemented");
#if defined(MT5BRIDGE_INTERNAL_TESTING)
        } else if (std::strcmp(method, "test_dispatch_transport") == 0) {
            // This branch is test-only: it exercises the private Python adapter
            // through the existing runtime admission/GIL path without adding a
            // production C ABI order-send method.
            constexpr char request_payload[] =
                "{\"action\":1,\"type\":0,\"symbol\":\"EURUSD\","
                "\"volume\":0.01}";
            mt5bridge::OperationRecord record;
            record.key.account = mt5bridge::AccountKey{"Fake-Server", 42};
            record.key.trade_id = 1;
            record.key.operation_id = 1;
            record.request_payload.assign(
                reinterpret_cast<const std::uint8_t *>(request_payload),
                reinterpret_cast<const std::uint8_t *>(request_payload) +
                    std::strlen(request_payload));
            const auto test_baseline = mt5bridge::ReconciliationBaseline::restore(
                record.key.account, 1, 0, 0, 0, 0, 0);
            if (!test_baseline) {
                set_error("test reconciliation baseline could not be created");
                return -1;
            }
            record.reconciliation_descriptor = mt5bridge::ReconciliationDescriptor{
                record.key.account,
                *test_baseline,
                {mt5bridge::expect_reconciliation_transition(
                    mt5bridge::ReconciliationPredicateKind::active_order_present,
                    std::nullopt, false,
                    mt5bridge::ReconciliationTransition::absent_to_present, 7001),
                 mt5bridge::expect_reconciliation_transition(
                     mt5bridge::ReconciliationPredicateKind::history_deal_present,
                     std::nullopt, false,
                     mt5bridge::ReconciliationTransition::absent_to_present, 7002,
                     mt5bridge::ObservationWindow{0, 0})},
                mt5bridge::OperationState::filled,
                record.key.trade_id,
                record.key.operation_id};

            mt5bridge::runtime::Mt5PythonAccountProbe account_probe(mt5.get());
            mt5bridge::runtime::Mt5PythonDispatchTransport transport(
                mt5.get(), account_probe);
            const auto call = transport.submit_once(record);

            PyRef response(PyDict_New());
            if (!response) {
                set_python_error();
                return -1;
            }
            const char *status = "transport_failure";
            switch (call.status) {
            case mt5bridge::runtime::BackendCallStatus::broker_result:
                status = "broker_result";
                break;
            case mt5bridge::runtime::BackendCallStatus::account_mismatch:
                status = "account_mismatch";
                break;
            case mt5bridge::runtime::BackendCallStatus::transport_failure:
                status = "transport_failure";
                break;
            }
            const char *disposition = "reconciling";
            switch (call.disposition) {
            case mt5bridge::runtime::BrokerResultDisposition::accepted:
                disposition = "accepted";
                break;
            case mt5bridge::runtime::BrokerResultDisposition::rejected:
                disposition = "rejected";
                break;
            case mt5bridge::runtime::BrokerResultDisposition::reconciling:
                disposition = "reconciling";
                break;
            }
            PyRef status_value(PyUnicode_FromString(status));
            PyRef disposition_value(PyUnicode_FromString(disposition));
            PyRef retcode_value(PyLong_FromUnsignedLong(call.retcode));
            if (!status_value || !disposition_value || !retcode_value ||
                PyDict_SetItemString(response.get(), "status", status_value.get()) != 0 ||
                PyDict_SetItemString(response.get(), "disposition",
                                     disposition_value.get()) != 0 ||
                PyDict_SetItemString(response.get(), "retcode", retcode_value.get()) != 0) {
                set_python_error();
                return -1;
            }
            PyRef bindings(PyList_New(static_cast<Py_ssize_t>(
                call.reconciliation_bindings.size())));
            if (!bindings) {
                set_python_error();
                return -1;
            }
            for (std::size_t index = 0; index < call.reconciliation_bindings.size(); ++index) {
                const auto &binding = call.reconciliation_bindings[index];
                PyRef item(PyDict_New());
                PyRef correlation_id(
                    PyLong_FromUnsignedLongLong(binding.correlation_id));
                PyRef broker_ticket(PyLong_FromUnsignedLongLong(binding.broker_ticket));
                if (!item || !correlation_id || !broker_ticket ||
                    PyDict_SetItemString(item.get(), "correlation_id",
                                         correlation_id.get()) != 0 ||
                    PyDict_SetItemString(item.get(), "broker_ticket",
                                         broker_ticket.get()) != 0) {
                    set_python_error();
                    return -1;
                }
                if (PyList_SetItem(bindings.get(), static_cast<Py_ssize_t>(index),
                                   item.release()) != 0) {
                    set_python_error();
                    return -1;
                }
            }
            if (PyDict_SetItemString(response.get(), "reconciliation_bindings",
                                     bindings.get()) != 0) {
                set_python_error();
                return -1;
            }
            if (!call.raw_result.empty()) {
                PyRef raw(PyObject_CallFunction(
                    loads.get(), "s#", call.raw_result.data(),
                    static_cast<Py_ssize_t>(call.raw_result.size())));
                if (!raw || PyDict_SetItemString(response.get(), "raw_result", raw.get()) != 0) {
                    set_python_error();
                    return -1;
                }
            } else {
                if (PyDict_SetItemString(response.get(), "raw_result", Py_None) != 0) {
                    set_python_error();
                    return -1;
                }
            }
            result = std::move(response);
#endif
        } else {
            set_error("unknown method");
        }

        if (!result || result.get() == Py_None) {
            if (result && result.get() == Py_None)
                set_error("MetaTrader5 operation returned None (see last_error)");
            if (PyErr_Occurred())
                set_python_error();
            return -1;
        }

        PyRef compatible(json_compatible(result.get()));
        PyRef encoded(PyObject_CallFunctionObjArgs(dumps.get(), compatible.get(), nullptr));
        if (!encoded) {
            set_python_error();
            return -1;
        }
        const char *text = PyUnicode_AsUTF8(encoded.get());
        if (!text) {
            set_python_error();
            return -1;
        }
        const std::size_t size = std::strlen(text) + 1;
        char *copy = static_cast<char *>(std::malloc(size));
        if (!copy) {
            set_error("failed to allocate response");
            return -1;
        }
        std::memcpy(copy, text, size);
        *response_json = copy;
        return 0;
    }();
    return status;
} catch (...) {
    set_current_exception_error();
    return -1;
}

MT5BRIDGE_API void mt5bridge_free(char *response_json) { std::free(response_json); }

MT5BRIDGE_API const char *mt5bridge_last_error() {
    return g_last_error.empty() ? nullptr : g_last_error.c_str();
}

} // extern "C"
