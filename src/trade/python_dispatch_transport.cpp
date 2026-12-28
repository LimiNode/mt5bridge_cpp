/// \file python_dispatch_transport.cpp
/// \brief Implements the private embedded-Python dispatch transport.

#ifndef PY_SSIZE_T_CLEAN
#define PY_SSIZE_T_CLEAN
#endif
#include <Python.h>

#include "python_dispatch_transport.hpp"
#include "managed_open_capability_collector.hpp"
#include "managed_execution_trace.hpp"
#include "python_ref.hpp"
#include "typed_managed_open_binding.hpp"
#include "managed_opening_quantity_contract.hpp"
#include "managed_quantity.hpp"

#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace mt5bridge::runtime {
namespace {

/// \brief Reads one dictionary item or object attribute as a new reference.
/// \param object Borrowed Python object.
/// \param name Field name to read.
/// \return Owned field reference, or empty when the field is absent.
PyRef field(PyObject *object, const char *name) {
    if (!object)
        return PyRef();
    if (PyDict_Check(object)) {
        PyObject *value = PyDict_GetItemString(object, name);
        if (!value)
            return PyRef();
        Py_INCREF(value);
        return PyRef(value);
    }
    PyObject *value = PyObject_GetAttrString(object, name);
    if (!value)
        PyErr_Clear();
    return PyRef(value);
}

/// \brief Reads one required non-negative integer field.
/// \param object Borrowed Python result object.
/// \param name Field name to read.
/// \param[out] value Receives the converted integer.
/// \return True when the field is present and representable as uint64.
bool read_uint64(PyObject *object, const char *name, std::uint64_t *value) {
    PyRef item(field(object, name));
    if (!item || !PyLong_CheckExact(item.get())) {
        PyErr_Clear();
        return false;
    }
    const unsigned long long converted = PyLong_AsUnsignedLongLong(item.get());
    if (PyErr_Occurred()) {
        PyErr_Clear();
        return false;
    }
    *value = static_cast<std::uint64_t>(converted);
    return true;
}

/// \brief Reads one signed 32-bit integer field.
/// \param object Borrowed Python result object.
/// \param name Field name to read.
/// \param[out] value Receives the converted integer.
/// \return True when the field is present and representable as int32.
bool read_int32(PyObject *object, const char *name, std::int32_t *value) {
    PyRef item(field(object, name));
    if (!item || !PyLong_CheckExact(item.get())) {
        PyErr_Clear();
        return false;
    }
    const long long converted = PyLong_AsLongLong(item.get());
    if (PyErr_Occurred() ||
        converted < (std::numeric_limits<std::int32_t>::min)() ||
        converted > (std::numeric_limits<std::int32_t>::max)()) {
        PyErr_Clear();
        return false;
    }
    *value = static_cast<std::int32_t>(converted);
    return true;
}

/// \brief Reads one unsigned 32-bit integer field.
/// \param object Borrowed Python result object.
/// \param name Field name to read.
/// \param[out] value Receives the converted integer.
/// \return True when the field is present and representable as uint32.
bool read_uint32(PyObject *object, const char *name, std::uint32_t *value) {
    std::uint64_t converted = 0;
    if (!read_uint64(object, name, &converted) ||
        converted > (std::numeric_limits<std::uint32_t>::max)())
        return false;
    *value = static_cast<std::uint32_t>(converted);
    return true;
}

/// \brief Validates one required finite numeric field.
/// \param object Borrowed Python result object.
/// \param name Field name to read.
/// \return True when the field is a finite Python float or integer.
bool read_double(PyObject *object, const char *name, double *value = nullptr) {
    PyRef item(field(object, name));
    if (!item || item.get() == Py_None ||
        (!PyFloat_CheckExact(item.get()) && !PyLong_CheckExact(item.get()))) {
        PyErr_Clear();
        return false;
    }
    const double converted = PyFloat_AsDouble(item.get());
    if (PyErr_Occurred() || !std::isfinite(converted)) {
        PyErr_Clear();
        return false;
    }
    if (value)
        *value = converted;
    return true;
}

/// \brief Validates one finite, strictly positive broker volume.
/// \param object Borrowed Python request mapping.
/// \param name Request field name.
/// \return True when the field is a positive finite number.
bool read_positive_double(PyObject *object, const char *name) {
    PyRef item(field(object, name));
    if (!item || item.get() == Py_None ||
        (!PyFloat_Check(item.get()) && !PyLong_Check(item.get()))) {
        PyErr_Clear();
        return false;
    }
    const double converted = PyFloat_AsDouble(item.get());
    if (PyErr_Occurred() || !std::isfinite(converted) || converted <= 0.0) {
        PyErr_Clear();
        return false;
    }
    return true;
}

/// \brief Validates one required UTF-8 text field.
/// \param object Borrowed Python result object.
/// \param name Field name to read.
/// \return True when the field is a valid Python Unicode value.
bool read_text(PyObject *object, const char *name) {
    PyRef item(field(object, name));
    if (!item || item.get() == Py_None || !PyUnicode_Check(item.get())) {
        PyErr_Clear();
        return false;
    }
    return PyUnicode_AsUTF8(item.get()) != nullptr;
}

/// \brief Decodes `account_info()` into the immutable journal account key.
/// \param object Borrowed account-info object.
/// \return Complete account identity, or empty for malformed data.
std::optional<AccountKey> decode_account(PyObject *object) {
    PyRef server(field(object, "server"));
    std::uint64_t login = 0;
    if (!server || server.get() == Py_None || !PyUnicode_Check(server.get()) ||
        !read_uint64(object, "login", &login)) {
        PyErr_Clear();
        return std::nullopt;
    }
    Py_ssize_t length = 0;
    const char *server_text = PyUnicode_AsUTF8AndSize(server.get(), &length);
    if (!server_text || length <= 0 ||
        std::char_traits<char>::length(server_text) != static_cast<std::size_t>(length)) {
        PyErr_Clear();
        return std::nullopt;
    }
    AccountKey account{server_text, login};
    return account.valid() ? std::optional<AccountKey>(std::move(account)) : std::nullopt;
}

/// \brief Clears any Python error and returns an unresolved transport failure.
/// \return Failure result without broker retcode or raw payload.
BackendCallResult transport_failure() {
    PyErr_Clear();
    return {BackendCallStatus::transport_failure,
            BrokerResultDisposition::reconciling, 0, {}};
}

/// \brief Clears any Python error and reports a final-account mismatch.
/// \return Account-mismatch result without broker evidence.
BackendCallResult account_mismatch() {
    PyErr_Clear();
    return {BackendCallStatus::account_mismatch,
            BrokerResultDisposition::reconciling, 0, {}};
}

/// \brief Tests whether an MT5 retcode is a definitive broker rejection.
/// \param retcode MqlTradeResult return code.
/// \return True when the operation is known not to require fill reconciliation.
bool deterministic_rejection(std::uint32_t retcode) {
    switch (retcode) {
    case 10004: // TRADE_RETCODE_REQUOTE: a new quote requires a new command.
    case 10006: // TRADE_RETCODE_REJECT
    case 10007: // TRADE_RETCODE_CANCEL
    case 10011: // TRADE_RETCODE_ERROR
    case 10013: // TRADE_RETCODE_INVALID
    case 10014: // TRADE_RETCODE_INVALID_VOLUME
    case 10015: // TRADE_RETCODE_INVALID_PRICE
    case 10016: // TRADE_RETCODE_INVALID_STOPS
    case 10017: // TRADE_RETCODE_TRADE_DISABLED
    case 10018: // TRADE_RETCODE_MARKET_CLOSED
    case 10019: // TRADE_RETCODE_NO_MONEY
    case 10020: // TRADE_RETCODE_PRICE_CHANGED
    case 10021: // TRADE_RETCODE_PRICE_OFF
    case 10022: // TRADE_RETCODE_INVALID_EXPIRATION
    case 10024: // TRADE_RETCODE_TOO_MANY_REQUESTS
    case 10025: // TRADE_RETCODE_NO_CHANGES
    case 10026: // TRADE_RETCODE_SERVER_DISABLES_AT
    case 10027: // TRADE_RETCODE_CLIENT_DISABLES_AT
    case 10029: // TRADE_RETCODE_FROZEN
    case 10030: // TRADE_RETCODE_INVALID_FILL
    case 10032: // TRADE_RETCODE_ONLY_REAL
    case 10033: // TRADE_RETCODE_LIMIT_ORDERS
    case 10034: // TRADE_RETCODE_LIMIT_VOLUME
    case 10035: // TRADE_RETCODE_INVALID_ORDER
    case 10036: // TRADE_RETCODE_POSITION_CLOSED
    case 10038: // TRADE_RETCODE_INVALID_CLOSE_VOLUME
    case 10039: // TRADE_RETCODE_CLOSE_ORDER_EXIST
    case 10040: // TRADE_RETCODE_LIMIT_POSITIONS
    case 10041: // TRADE_RETCODE_REJECT_CANCEL
    case 10042: // TRADE_RETCODE_LONG_ONLY
    case 10043: // TRADE_RETCODE_SHORT_ONLY
    case 10044: // TRADE_RETCODE_CLOSE_ONLY
    case 10045: // TRADE_RETCODE_FIFO_CLOSE
    case 10046: // TRADE_RETCODE_HEDGE_PROHIBITED
        return true;
    default:
        return false;
    }
}

PyRef json_compatible(PyObject *value);

/// \brief MT5 expands a sparse request to a full TradeRequest with typed defaults.
bool default_echo_field(PyObject *key, PyObject *value) {
    if (!PyUnicode_CheckExact(key))
        return false;
    Py_ssize_t length = 0;
    const auto *text = PyUnicode_AsUTF8AndSize(key, &length);
    if (!text || length <= 0)
        return false;
    const std::string name(text, static_cast<std::size_t>(length));
    if (name == "symbol" || name == "comment")
        return PyUnicode_CheckExact(value) && PyUnicode_GET_LENGTH(value) == 0;
    if (name == "volume" || name == "price" || name == "stoplimit" ||
        name == "sl" || name == "tp")
        return PyFloat_CheckExact(value) && PyFloat_AS_DOUBLE(value) == 0.0;
    if (name == "magic" || name == "order" || name == "deviation" || name == "type" ||
        name == "type_filling" || name == "type_time" || name == "expiration" ||
        name == "position" || name == "position_by")
        return PyLong_CheckExact(value) && PyObject_IsTrue(value) == 0;
    return false;
}

/// \brief Requires the nested request echo returned by `order_send`.
/// \param result Borrowed result dictionary or namedtuple.
/// \return True when `request` normalizes to a JSON object.
bool validate_request_echo(PyObject *result, PyObject *expected) {
    PyRef request(field(result, "request"));
    if (!request || request.get() == Py_None)
        return false;
    PyRef normalized(json_compatible(request.get()));
    if (!normalized || !PyDict_CheckExact(normalized.get()))
        return false;
    if (!expected)
        return true;
    // MT5 also echoes defaults for unset MqlTradeRequest fields. Check every
    // transmitted primitive without allowing bool/int or int/float coercion.
    PyObject *key = nullptr;
    PyObject *value = nullptr;
    Py_ssize_t pos = 0;
    while (PyDict_Next(expected, &pos, &key, &value)) {
        auto *echo = PyDict_GetItemWithError(normalized.get(), key);
        if (!echo || Py_TYPE(echo) != Py_TYPE(value) ||
            PyObject_RichCompareBool(echo, value, Py_EQ) != 1)
            return false;
    }
    pos = 0;
    while (PyDict_Next(normalized.get(), &pos, &key, &value)) {
        const auto transmitted = PyDict_Contains(expected, key);
        if (transmitted < 0 || (!transmitted && !default_echo_field(key, value)))
            return false;
    }
    return true;
}

/// \brief Validates the bounded broker-request shape before `order_send`.
/// \param request Decoded Python request mapping.
/// \param record Durable operation carrying the managed contract.
/// \return True for a bounded request shape.
/// \note This is deliberately not a managed symbol/side authority. That
/// binding belongs to the sealed factory; this gate rejects malformed,
/// non-DEAL, and close-only OPEN payloads before any broker call.
bool validate_request_shape(PyObject *request, const OperationRecord &record) {
    if (!request || !PyDict_Check(request))
        return false;

    std::uint64_t action = 0;
    std::uint64_t type = 0;
    if (!read_uint64(request, "action", &action) ||
        !read_uint64(request, "type", &type) || type > 5 ||
        !read_positive_double(request, "volume") || !read_text(request, "symbol"))
        return false;

    if (record.operation_kind == OperationKind::open &&
        (action != 1 || (type != 0 && type != 1)))
        return false;

    PyRef symbol(field(request, "symbol"));
    const char *symbol_text = symbol ? PyUnicode_AsUTF8(symbol.get()) : nullptr;
    if (!symbol_text || *symbol_text == '\0')
        return false;

    // A private OPEN must not smuggle a position-targeted close/reversal.
    if (record.operation_kind == OperationKind::open &&
        (field(request, "position") || field(request, "position_by")))
        return false;
    return true;
}

/// \brief Validates the durable subset of one `MqlTradeResult`.
/// \param result Borrowed result dictionary or namedtuple.
/// \param[out] fields Receives validated result fields needed by the journal.
/// \return True only when every required result field is well-typed.
struct ValidatedResultFields {
    std::uint32_t retcode = 0;
    std::uint64_t order = 0;
    std::uint64_t deal = 0;
    std::int32_t external = 0;
    double volume = 0;
};

bool validate_result(PyObject *result, ValidatedResultFields *fields, PyObject *expected) {
    std::uint32_t ignored_request_id = 0;
    if (!read_uint32(result, "retcode", &fields->retcode) ||
        !read_int32(result, "retcode_external", &fields->external) ||
        !read_uint32(result, "request_id", &ignored_request_id) ||
        !read_uint64(result, "order", &fields->order) ||
        !read_uint64(result, "deal", &fields->deal) ||
        !read_double(result, "volume", &fields->volume) || !read_double(result, "price") ||
        !read_double(result, "bid") || !read_double(result, "ask") ||
        !read_text(result, "comment") || !validate_request_echo(result, expected) ||
        (expected && deterministic_rejection(fields->retcode) && fields->deal))
        return false;
    return true;
}

/// \brief PLACED or DONE acknowledges this typed OPEN, not any execution quantity.
bool accepted_order_only(const OperationRecord &record, const ValidatedResultFields &fields) {
    if (record.request_encoding != RequestPayloadEncoding::typed_managed_open ||
        !fields.order || fields.deal || fields.external ||
        (fields.retcode != 10008 && fields.retcode != 10009))
        return false;
    const auto intent = dispatch::decode_typed_managed_open_binding(record.request_payload);
    if (!intent || intent->quantity_domain != dispatch::ManagedQuantityDomain::nanolots)
        return false;
    if (fields.volume == 0)
        return true;
    const auto volume = dispatch::exact_observed_quantity(fields.volume, intent->broker_volume);
    return volume && volume->managed_logical_units() <= intent->logical_volume;
}

/// \brief Extracts result-derived broker identities for unknown predicates.
/// \param record Durable operation carrying the correlation contract.
/// \param fields Validated order/deal tickets from one broker result.
/// \return Complete bindings, or empty when a required identity is unavailable.
std::vector<ReconciliationBinding> extract_bindings(
    const OperationRecord &record, const ValidatedResultFields &fields) {
    if (!record.reconciliation_descriptor || !record.reconciliation_descriptor->valid())
        return {};
    if (accepted_order_only(record, fields))
        return {{1, fields.order}};

    std::vector<ReconciliationBinding> bindings;
    bindings.reserve(record.reconciliation_descriptor->predicates.size());
    for (const auto &predicate : record.reconciliation_descriptor->predicates) {
        if (predicate.ticket != 0)
            continue;

        std::uint64_t broker_ticket = 0;
        switch (predicate.kind) {
        case ReconciliationPredicateKind::active_order_present:
        case ReconciliationPredicateKind::broker_order_present:
        case ReconciliationPredicateKind::history_order_present:
            broker_ticket = fields.order;
            break;
        case ReconciliationPredicateKind::history_deal_present:
            broker_ticket = fields.deal;
            break;
        case ReconciliationPredicateKind::position_present:
            // Durable unknown position predicates are rejected by descriptor
            // validation until an observation-derived resolver exists.
            return {};
        case ReconciliationPredicateKind::active_order_absent:
        case ReconciliationPredicateKind::position_absent:
        case ReconciliationPredicateKind::history_order_absent:
        case ReconciliationPredicateKind::history_deal_absent:
            return {};
        }
        if (broker_ticket == 0)
            return {};
        bindings.push_back({predicate.correlation_id, broker_ticket});
    }
    return bindings;
}

/// \brief Converts a result dictionary or namedtuple to a JSON-ready mapping.
/// \param result Borrowed result object.
/// \return Owned dictionary reference, or empty for unsupported results.
PyRef json_compatible(PyObject *value) {
    PyRef asdict(field(value, "_asdict"));
    if (asdict && PyCallable_Check(asdict.get())) {
        PyRef mapped(PyObject_CallObject(asdict.get(), nullptr));
        if (!mapped)
            return PyRef();
        return json_compatible(mapped.get());
    }
    if (PyDict_Check(value)) {
        PyRef normalized(PyDict_New());
        if (!normalized)
            return PyRef();
        PyObject *key = nullptr;
        PyObject *item = nullptr;
        Py_ssize_t position = 0;
        while (PyDict_Next(value, &position, &key, &item)) {
            PyRef converted(json_compatible(item));
            if (!converted || PyDict_SetItem(normalized.get(), key, converted.get()) != 0)
                return PyRef();
        }
        return normalized;
    }
    if (PyTuple_Check(value) || PyList_Check(value)) {
        const Py_ssize_t size = PySequence_Size(value);
        if (size < 0)
            return PyRef();
        PyRef normalized(PyList_New(size));
        if (!normalized)
            return PyRef();
        for (Py_ssize_t index = 0; index < size; ++index) {
            PyObject *item = PySequence_GetItem(value, index);
            PyRef converted(json_compatible(item));
            Py_XDECREF(item);
            if (!converted || PyList_SetItem(normalized.get(), index, converted.release()) != 0)
                return PyRef();
        }
        return normalized;
    }
    Py_INCREF(value);
    return PyRef(value);
}

/// \brief Serializes the complete validated result as UTF-8 JSON.
/// \param result Borrowed result object.
/// \return Opaque bytes, or empty when conversion/serialization fails.
std::optional<std::vector<std::uint8_t>> serialize_result(PyObject *result) {
    PyRef compatible(json_compatible(result));
    if (!compatible || !PyDict_Check(compatible.get())) {
        PyErr_Clear();
        return std::nullopt;
    }
    PyRef json_module(PyImport_ImportModule("json"));
    PyRef dumps(json_module ? PyObject_GetAttrString(json_module.get(), "dumps") : nullptr);
    if (!json_module || !dumps || !PyCallable_Check(dumps.get())) {
        PyErr_Clear();
        return std::nullopt;
    }
    PyRef encoded(PyObject_CallFunctionObjArgs(dumps.get(), compatible.get(), nullptr));
    if (!encoded || !PyUnicode_Check(encoded.get())) {
        PyErr_Clear();
        return std::nullopt;
    }
    const char *text = PyUnicode_AsUTF8(encoded.get());
    if (!text) {
        PyErr_Clear();
        return std::nullopt;
    }
    return std::vector<std::uint8_t>(text, text + std::char_traits<char>::length(text));
}

/// \brief Decodes the exact stored UTF-8 bytes under the caller's GIL.
PyRef load_json(const std::vector<std::uint8_t> &bytes) {
    if (bytes.empty() || bytes.size() > static_cast<std::size_t>(PY_SSIZE_T_MAX))
        return PyRef();
    PyRef json(PyImport_ImportModule("json"));
    PyRef loads(json ? PyObject_GetAttrString(json.get(), "loads") : nullptr);
    return PyRef(loads && PyCallable_Check(loads.get())
        ? PyObject_CallFunction(loads.get(), "s#",
              reinterpret_cast<const char *>(bytes.data()), static_cast<Py_ssize_t>(bytes.size()))
        : nullptr);
}

} // namespace

PyObject *decode_dispatch_request(const OperationRecord &record) {
    try {
        const auto typed = record.request_encoding != RequestPayloadEncoding::opaque;
        if (!valid_request_payload_encoding(record.request_encoding))
            return nullptr;
        const auto binding = typed
            ? dispatch::decode_typed_managed_open_binding(record.request_payload)
            : std::optional<dispatch::TypedManagedOpenBinding>{};
        if (typed && (!binding || !record.valid() ||
                      !dispatch::typed_managed_open_record_valid(record))) {
            PyErr_Clear();
            return nullptr;
        }
        const auto &bytes = typed ? binding->request_json : record.request_payload;
        auto request = load_json(bytes);
        if (binding && binding->cancel) {
            std::uint64_t action = 0;
            std::uint64_t ticket = 0;
            if (!request || !PyDict_CheckExact(request.get()) || PyDict_Size(request.get()) != 2 ||
                !read_uint64(request.get(), "action", &action) || action != 8 ||
                !read_uint64(request.get(), "order", &ticket) || ticket != binding->cancel->order) {
                PyErr_Clear();
                return nullptr;
            }
            return request.release();
        }
        if (!request || !validate_request_shape(request.get(), record)) {
            PyErr_Clear();
            return nullptr;
        }
        if (typed) {
            // Canonical bytes already forbid duplicate/extraneous keys. Check the
            // actual decoder result too: Python replacement/coercion is not proof.
            const auto integer_equals = [&](const char *name, std::uint64_t expected) {
                auto *value = PyDict_GetItemString(request.get(), name);
                if (!value || !PyLong_CheckExact(value))
                    return false;
                const auto decoded = PyLong_AsUnsignedLongLong(value);
                return !PyErr_Occurred() && decoded == expected;
            };
            auto *symbol = PyDict_GetItemString(request.get(), "symbol");
            auto *volume = PyDict_GetItemString(request.get(), "volume");
            auto *price = PyDict_GetItemString(request.get(), "price");
            const auto fields = 5 + binding->close.has_value() + binding->quote.has_value() +
                                binding->deviation_points.has_value();
            Py_ssize_t length = 0;
            const char *text = symbol && PyUnicode_CheckExact(symbol)
                ? PyUnicode_AsUTF8AndSize(symbol, &length) : nullptr;
            const auto quantity = dispatch::ManagedOpeningQuantity::from_canonical_fields(
                binding->broker_volume.scale, binding->broker_volume.step_units,
                binding->broker_volume.units,
                binding->broker_volume.units / binding->broker_volume.step_units,
                binding->logical_volume);
            if (!PyDict_CheckExact(request.get()) ||
                PyDict_Size(request.get()) != fields ||
                (binding->quote && (!price || !PyFloat_CheckExact(price) ||
                    PyFloat_AS_DOUBLE(price) != (binding->side == 0 ? binding->quote->ask :
                                                                       binding->quote->bid))) ||
                (binding->deviation_points && !integer_equals("deviation", *binding->deviation_points)) ||
                (binding->close && !integer_equals("position", binding->close->ticket)) ||
                !integer_equals("action", 1) || !integer_equals("type", binding->side) ||
                !integer_equals("type_filling", binding->filling) || !text || length < 0 ||
                std::string(text, static_cast<std::size_t>(length)) != binding->symbol ||
                !volume || !PyFloat_CheckExact(volume) || !quantity ||
                !dispatch::matches_managed_opening_quantity(PyFloat_AS_DOUBLE(volume), *quantity)) {
                PyErr_Clear();
                return nullptr;
            }
        }
        return request.release();
    } catch (...) {
        PyErr_Clear();
        return nullptr;
    }
}

std::optional<std::uint32_t> decode_managed_receipt(const OperationRecord &record) {
    PyRef expected(decode_dispatch_request(record));
    auto result = load_json(record.result_payload);
    ValidatedResultFields fields;
    if (record.request_encoding == RequestPayloadEncoding::opaque || !expected || !result ||
        !validate_result(result.get(), &fields, expected.get()) ||
        record.order_first.has_value() != accepted_order_only(record, fields) ||
        (record.operation_state == OperationState::rejected && !deterministic_rejection(fields.retcode)) ||
        extract_bindings(record, fields) != record.reconciliation_bindings) {
        PyErr_Clear();
        return std::nullopt;
    }
    return fields.retcode;
}

std::optional<AccountKey> Mt5PythonAccountProbe::current_account() {
    if (!mt5_)
        return std::nullopt;
    PyRef snapshot(PyObject_CallMethod(reinterpret_cast<PyObject *>(mt5_), "account_info",
                                       nullptr));
    if (!snapshot)
        return std::nullopt;
    std::uint32_t mode = 0;
    if (require_demo_ && (!read_uint32(snapshot.get(), "trade_mode", &mode) || mode != 0))
        return std::nullopt;
    return decode_account(snapshot.get());
}

BackendCallResult Mt5PythonDispatchTransport::submit_once(const OperationRecord &record) {
    if (!mt5_ || !record.key.valid() || record.request_payload.empty() ||
        record.request_encoding != RequestPayloadEncoding::opaque ||
        dispatch::is_typed_managed_open_payload(record.request_payload) ||
        record.request_payload.size() > static_cast<std::size_t>(PY_SSIZE_T_MAX))
        return transport_failure();
    return submit_checked(record, nullptr);
}

BackendCallResult Mt5PythonDispatchTransport::submit_checked(
    const OperationRecord &record, const trade::ManagedOpenCapabilitySnapshot *source) {
    const auto fail = []([[maybe_unused]] const char *reason) {
#if defined(MT5BRIDGE_INTERNAL_TESTING)
        trade::execution_trace.transport = reason;
#endif
        return transport_failure();
    };
    try {
        PyRef request(decode_dispatch_request(record));
        if (!request)
            return fail("request_decode");

        PyRef order_send(PyObject_GetAttrString(reinterpret_cast<PyObject *>(mt5_), "order_send"));
        if (!order_send || !PyCallable_Check(order_send.get()))
            return fail("order_send_lookup");

        const bool typed = record.request_encoding != RequestPayloadEncoding::opaque;
        PyRef expected(typed ? PyDict_Copy(request.get()) : nullptr);
        if (typed && !expected)
            return fail("request_copy");
        const auto current = account_probe_.current_account();
#if defined(MT5BRIDGE_INTERNAL_TESTING)
        auto &trace = trade::execution_trace;
        ++trace.probes;
        if (current && *current == record.key.account)
            ++trace.matched;
        trace.transport = "account_mismatch";
        if (source)
            trace.send = source->diagnostic_ages_ms();
#endif
        if (!current || *current != record.key.account)
            return account_mismatch();
        // The probe itself can block. Expiry here is past the durable barrier.
        if (typed && (!source || !source->within_deadlines()))
            return fail(source ? "deadline" : "missing_source");

        PyRef result(PyObject_CallFunctionObjArgs(order_send.get(), request.get(), nullptr));
        if (!result || result.get() == Py_None)
            return fail(result ? "python_none" : "python_exception");

        ValidatedResultFields fields;
        if (!validate_result(result.get(), &fields, expected.get()))
            return fail("invalid_result");
        const auto raw = serialize_result(result.get());
        if (!raw || raw->empty())
            return fail("serialization");
#if defined(MT5BRIDGE_INTERNAL_TESTING)
        trace.transport = "broker_result";
#endif
        const auto disposition = deterministic_rejection(fields.retcode)
            ? BrokerResultDisposition::rejected : accepted_order_only(record, fields)
            ? BrokerResultDisposition::accepted : BrokerResultDisposition::reconciling;
        return {BackendCallStatus::broker_result, disposition,
                fields.retcode, *raw, extract_bindings(record, fields)};
    } catch (...) {
        return fail("native_exception");
    }
}

} // namespace mt5bridge::runtime
