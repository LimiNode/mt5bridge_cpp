#pragma once

/// \file python_fields.hpp
/// \brief Shared GIL-bound field primitives; callers own absence and error policy.

#include "python_ref.hpp"

#include <cmath>
#include <cstdint>

namespace mt5bridge::runtime {

/// \brief Return a strong reference, preserving attribute errors for the caller.
inline PyRef trade_field(PyObject *object, const char *name) {
    if (!object)
        return PyRef();
    if (!PyDict_Check(object))
        return PyRef(PyObject_GetAttrString(object, name));
    auto *value = PyDict_GetItemString(object, name);
    Py_XINCREF(value);
    return PyRef(value);
}

/// \brief Convert an already type-checked integer; leave overflow for caller diagnostics.
inline bool unsigned_value(PyObject *item, std::uint64_t &value) {
    const auto converted = PyLong_AsUnsignedLongLong(item);
    if (PyErr_Occurred())
        return false;
    value = static_cast<std::uint64_t>(converted);
    return true;
}

/// \brief Required broker identities exclude bool, numeric coercion and subclasses.
inline bool exact_unsigned(PyObject *item, std::uint64_t &value) {
    return item && PyLong_CheckExact(item) && unsigned_value(item, value);
}

/// \brief Convert an already type-checked number without imposing a finiteness policy.
inline bool numeric_value(PyObject *item, double &value) {
    value = PyFloat_AsDouble(item);
    return !PyErr_Occurred();
}

/// \brief Authoritative numbers must be exact Python scalar types and finite.
inline bool exact_finite(PyObject *item, double &value) {
    return item && (PyFloat_CheckExact(item) || PyLong_CheckExact(item)) &&
           numeric_value(item, value) && std::isfinite(value);
}

} // namespace mt5bridge::runtime
