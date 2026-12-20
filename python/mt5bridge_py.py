# MIT License
#
# Copyright (c) 2025 Aster Seker
#
# Permission is hereby granted, free of charge, to any person obtaining a copy
# of this software and associated documentation files (the "Software"), to deal
# in the Software without restriction, including without limitation the rights
# to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
# copies of the Software, and to permit persons to whom the Software is
# furnished to do so, subject to the following conditions:
#
# The above copyright notice and this permission notice shall be included in all
# copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
# AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
# LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
# OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
# SOFTWARE.

## \file mt5bridge_py.py
#  \brief Provides a thin ctypes binding to the mt5bridge control-plane ABI.

"""Python bindings to the mt5bridge C++ library."""

from __future__ import annotations

import ctypes
import json
import os
from ctypes import (
    POINTER,
    Structure,
    byref,
    c_char,
    c_char_p,
    c_double,
    c_int,
    c_int64,
    c_uint32,
    c_uint64,
    c_void_p,
    c_wchar_p,
)

## \brief ABI version required by this ctypes adapter.
_ABI_VERSION = 8
_TRADE_API_VERSION = 2


class Mt5OrdersRequest(Structure):
    """Filters an active-order observation query."""

    _fields_ = [("symbol_utf8", c_char_p), ("group_utf8", c_char_p), ("ticket", c_uint64), ("reserved", c_uint32)]


class Mt5PositionsRequest(Structure):
    """Filters an active-position observation query."""

    _fields_ = [
        ("symbol_utf8", c_char_p),
        ("group_utf8", c_char_p),
        ("ticket", c_uint64),
        ("identifier", c_uint64),
        ("reserved", c_uint32),
    ]


class Mt5HistoryOrdersRequest(Structure):
    """Bounds history orders in UTC milliseconds."""

    _fields_ = [
        ("from_msc", c_int64), ("to_msc", c_int64), ("group_utf8", c_char_p),
        ("order_ticket", c_uint64), ("position_id", c_uint64), ("reserved", c_uint32),
    ]


class Mt5HistoryDealsRequest(Structure):
    """Bounds history deals in UTC milliseconds."""

    _fields_ = [
        ("from_msc", c_int64), ("to_msc", c_int64), ("group_utf8", c_char_p),
        ("deal_ticket", c_uint64), ("order_ticket", c_uint64),
        ("position_id", c_uint64), ("reserved", c_uint32),
    ]


class Mt5OrderSnapshot(Structure):
    """Typed order/history-order evidence returned by the DLL."""

    _fields_ = [
        ("ticket", c_uint64), ("position_id", c_uint64), ("position_by_id", c_uint64),
        ("magic", c_uint64), ("type", c_uint32), ("state", c_uint32),
        ("reason", c_uint32), ("type_time", c_uint32), ("type_filling", c_uint32),
        ("volume_initial", c_double), ("volume_current", c_double),
        ("price_open", c_double), ("price_current", c_double), ("price_stoplimit", c_double),
        ("sl", c_double), ("tp", c_double), ("time_setup_msc", c_int64),
        ("time_done_msc", c_int64), ("time_expiration_msc", c_int64),
        ("symbol", c_char * 64), ("comment", c_char * 128), ("external_id", c_char * 128),
        ("known_fields", c_uint64), ("reserved", c_uint32 * 2),
    ]


# History orders intentionally use the same evidence shape as active orders.
Mt5HistoryOrderSnapshot = Mt5OrderSnapshot


class Mt5PositionSnapshot(Structure):
    """Typed active-position evidence returned by the DLL."""

    _fields_ = [
        ("ticket", c_uint64), ("identifier", c_uint64), ("magic", c_uint64),
        ("type", c_uint32), ("reason", c_uint32), ("volume", c_double),
        ("price_open", c_double), ("price_current", c_double), ("sl", c_double),
        ("tp", c_double), ("profit", c_double), ("swap", c_double),
        ("time_msc", c_int64), ("time_update_msc", c_int64), ("symbol", c_char * 64),
        ("comment", c_char * 128), ("external_id", c_char * 128),
        ("known_fields", c_uint64), ("reserved", c_uint32 * 2),
    ]


class Mt5DealSnapshot(Structure):
    """Typed history-deal evidence returned by the DLL."""

    _fields_ = [
        ("ticket", c_uint64), ("order_ticket", c_uint64), ("position_id", c_uint64),
        ("magic", c_uint64), ("type", c_uint32), ("entry", c_uint32), ("reason", c_uint32),
        ("volume", c_double), ("price", c_double), ("profit", c_double),
        ("commission", c_double), ("swap", c_double), ("fee", c_double),
        ("time_msc", c_int64), ("symbol", c_char * 64), ("comment", c_char * 128),
        ("external_id", c_char * 128), ("known_fields", c_uint64), ("reserved", c_uint32 * 2),
    ]

class Mt5ManagerOptionsV1(Structure):
    """Borrowed start arguments. All string buffers live through the call."""

    _fields_ = [("struct_size", c_uint32), ("event_capacity", c_uint32),
                ("login", c_uint64), ("server_utf8", c_char_p), ("directory_utf8", c_char_p)]


class Mt5ManagerIntentV1(Structure):
    """Exact typed V1 contract. No raw order_send or broker request dictionary."""

    _fields_ = [("struct_size", c_uint32), ("action", c_uint32), ("trade_id", c_uint64),
                ("operation_id", c_uint64), ("nanolots", c_uint64), ("symbol_utf8", c_char_p),
                ("side", c_uint32), ("filling", c_uint32), ("execution", c_uint32),
                ("has_deviation", c_uint32), ("deviation_points", c_uint32), ("reserved", c_uint32)]


class Mt5ManagerSnapshotV1(Structure):
    """Host-owned snapshot of confirmed quantities, broker evidence and uncertainty."""

    _fields_ = [(name, c_uint64) for name in (
        "revision", "command_id", "command_trade_id", "command_operation_id", "trade_id",
        "operation_id", "requested_nanolots", "executed_nanolots", "open_nanolots",
        "pending_nanolots", "order_ticket", "deal_ticket", "position_identifier",
        "position_ticket")] + [(name, c_uint32) for name in (
            "action", "status", "trade_state", "certainty", "retcode", "barrier_reached",
            "needs_reconciliation", "command_complete", "command_action", "command_status")]


class Mt5ManagerEventV1(Structure):
    """Polling copies one event; no Python callback is registered with the DLL."""

    _fields_ = [("kind", c_uint32), ("command_event", c_uint32), ("last_delivered_revision", c_uint64),
                ("snapshot", Mt5ManagerSnapshotV1)]


class Mt5ManagerApiV1(Structure):
    """Optional C function table. CFUNCTYPE releases the GIL during worker joins."""

    _fields_ = [
        ("version", c_uint32), ("struct_size", c_uint32),
        ("start", ctypes.CFUNCTYPE(c_int, POINTER(Mt5ManagerOptionsV1), POINTER(c_uint64))),
        ("submit", ctypes.CFUNCTYPE(c_int, c_uint64, POINTER(Mt5ManagerIntentV1), POINTER(c_uint64))),
        ("snapshot", ctypes.CFUNCTYPE(c_int, c_uint64, POINTER(Mt5ManagerSnapshotV1))),
        ("poll", ctypes.CFUNCTYPE(c_int, c_uint64, POINTER(Mt5ManagerEventV1))),
        ("stop", ctypes.CFUNCTYPE(c_int, c_uint64)),
    ]


# Load the mt5bridge shared library.
_lib = ctypes.WinDLL(os.environ.get("MT5BRIDGE_DLL", "mt5_bridge.dll"))

# Configure argument and result types for exported functions.
_lib.mt5bridge_abi_version.argtypes = []
_lib.mt5bridge_abi_version.restype = ctypes.c_uint32
_lib.mt5bridge_initialize.argtypes = [c_wchar_p]
_lib.mt5bridge_initialize.restype = c_int
_lib.mt5bridge_shutdown.argtypes = []
_lib.mt5bridge_shutdown.restype = c_int
_lib.mt5bridge_eval_json.argtypes = [c_char_p, POINTER(c_void_p)]
_lib.mt5bridge_eval_json.restype = c_int
_lib.mt5bridge_free.argtypes = [c_void_p]
_lib.mt5bridge_free.restype = None
_lib.mt5bridge_last_error.argtypes = []
_lib.mt5bridge_last_error.restype = c_char_p
_lib.mt5bridge_trade_api_version.argtypes = []
_lib.mt5bridge_trade_api_version.restype = c_uint32

if _lib.mt5bridge_abi_version() != _ABI_VERSION:
    raise RuntimeError("incompatible mt5_bridge.dll ABI version")
if _lib.mt5bridge_trade_api_version() != _TRADE_API_VERSION:
    raise RuntimeError("incompatible mt5_bridge trade API version")


_lib.mt5bridge_query_orders.argtypes = [POINTER(Mt5OrdersRequest), POINTER(c_void_p)]
_lib.mt5bridge_query_orders.restype = c_int
_lib.mt5bridge_order_buffer_data.argtypes = [c_void_p]
_lib.mt5bridge_order_buffer_data.restype = POINTER(Mt5OrderSnapshot)
_lib.mt5bridge_order_buffer_size.argtypes = [c_void_p]
_lib.mt5bridge_order_buffer_size.restype = ctypes.c_size_t
_lib.mt5bridge_order_buffer_free.argtypes = [c_void_p]
_lib.mt5bridge_order_buffer_free.restype = None
_lib.mt5bridge_query_positions.argtypes = [POINTER(Mt5PositionsRequest), POINTER(c_void_p)]
_lib.mt5bridge_query_positions.restype = c_int
_lib.mt5bridge_position_buffer_data.argtypes = [c_void_p]
_lib.mt5bridge_position_buffer_data.restype = POINTER(Mt5PositionSnapshot)
_lib.mt5bridge_position_buffer_size.argtypes = [c_void_p]
_lib.mt5bridge_position_buffer_size.restype = ctypes.c_size_t
_lib.mt5bridge_position_buffer_free.argtypes = [c_void_p]
_lib.mt5bridge_position_buffer_free.restype = None
_lib.mt5bridge_query_history_orders.argtypes = [POINTER(Mt5HistoryOrdersRequest), POINTER(c_void_p)]
_lib.mt5bridge_query_history_orders.restype = c_int
_lib.mt5bridge_history_order_buffer_data.argtypes = [c_void_p]
_lib.mt5bridge_history_order_buffer_data.restype = POINTER(Mt5OrderSnapshot)
_lib.mt5bridge_history_order_buffer_size.argtypes = [c_void_p]
_lib.mt5bridge_history_order_buffer_size.restype = ctypes.c_size_t
_lib.mt5bridge_history_order_buffer_free.argtypes = [c_void_p]
_lib.mt5bridge_history_order_buffer_free.restype = None
_lib.mt5bridge_query_history_deals.argtypes = [POINTER(Mt5HistoryDealsRequest), POINTER(c_void_p)]
_lib.mt5bridge_query_history_deals.restype = c_int
_lib.mt5bridge_deal_buffer_data.argtypes = [c_void_p]
_lib.mt5bridge_deal_buffer_data.restype = POINTER(Mt5DealSnapshot)
_lib.mt5bridge_deal_buffer_size.argtypes = [c_void_p]
_lib.mt5bridge_deal_buffer_size.restype = ctypes.c_size_t
_lib.mt5bridge_deal_buffer_free.argtypes = [c_void_p]
_lib.mt5bridge_deal_buffer_free.restype = None


## \brief Raises the current DLL error when an ABI call fails.
#  \param code Status code returned by an mt5bridge function.
def _check_error(code: int) -> None:
    """Raise RuntimeError if ``code`` indicates failure."""
    if code != 0:
        err = _lib.mt5bridge_last_error()
        msg = err.decode("utf-8") if err else "unknown error"
        raise RuntimeError(msg)


def manager_api_v1() -> Mt5ManagerApiV1 | None:
    """Resolve the optional extension without making it mandatory for older DLLs."""
    get_api = getattr(_lib, "mt5bridge_manager_api_v1", None)
    if get_api is None:
        return None
    get_api.argtypes = [c_uint32, POINTER(Mt5ManagerApiV1)]
    get_api.restype = c_int
    table = Mt5ManagerApiV1()
    _check_error(get_api(ctypes.sizeof(table), byref(table)))
    if table.version != 1 or table.struct_size != ctypes.sizeof(table):
        raise RuntimeError("incompatible TradeManager extension")
    return table


## \brief Initializes the bridge with an explicit Python home directory.
#  \param python_home Python runtime directory used by embedded CPython.
def init(python_home: str) -> None:
    """Initialize the bridge runtime using the provided Python home path."""
    _check_error(_lib.mt5bridge_initialize(python_home))


## \brief Shuts down the MetaTrader connection and embedded runtime.
def shutdown() -> None:
    """Shut down the bridge runtime, freeing resources."""
    _check_error(_lib.mt5bridge_shutdown())


def _utf8(value: str | None) -> tuple[bytes | None, c_char_p]:
    """Keep encoded storage alive while a request crosses the DLL boundary."""
    encoded = value.encode("utf-8") if value else None
    return encoded, c_char_p(encoded) if encoded else c_char_p()


def _read_buffer(query, data, size, release, request, snapshot_type):
    """Run one typed query and copy its DLL-owned buffer before releasing it."""
    buffer = c_void_p()
    _check_error(query(byref(request), byref(buffer)))
    try:
        count = int(size(buffer))
        pointer = data(buffer)
        values = []
        for index in range(count):
            value = snapshot_type()
            ctypes.memmove(ctypes.byref(value), ctypes.addressof(pointer[index]), ctypes.sizeof(value))
            values.append(value)
        return values
    finally:
        release(buffer)


def orders(symbol: str | None = None, group: str | None = None, ticket: int = 0):
    """Return typed active-order snapshots."""
    symbol_bytes, symbol_ptr = _utf8(symbol)
    group_bytes, group_ptr = _utf8(group)
    request = Mt5OrdersRequest(symbol_ptr, group_ptr, ticket, 0)
    # Retain local byte objects until the call returns.
    _ = (symbol_bytes, group_bytes)
    return _read_buffer(
        _lib.mt5bridge_query_orders,
        _lib.mt5bridge_order_buffer_data,
        _lib.mt5bridge_order_buffer_size,
        _lib.mt5bridge_order_buffer_free,
        request,
        Mt5OrderSnapshot,
    )


def positions(
    symbol: str | None = None,
    group: str | None = None,
    ticket: int = 0,
    identifier: int = 0,
):
    """Return typed active-position snapshots."""
    symbol_bytes, symbol_ptr = _utf8(symbol)
    group_bytes, group_ptr = _utf8(group)
    request = Mt5PositionsRequest(symbol_ptr, group_ptr, ticket, identifier, 0)
    _ = (symbol_bytes, group_bytes)
    return _read_buffer(
        _lib.mt5bridge_query_positions,
        _lib.mt5bridge_position_buffer_data,
        _lib.mt5bridge_position_buffer_size,
        _lib.mt5bridge_position_buffer_free,
        request,
        Mt5PositionSnapshot,
    )


def history_orders(from_msc: int, to_msc: int, group: str | None = None,
                   order_ticket: int = 0, position_id: int = 0):
    """Return typed history-order snapshots for an inclusive UTC range."""
    group_bytes, group_ptr = _utf8(group)
    request = Mt5HistoryOrdersRequest(
        from_msc, to_msc, group_ptr, order_ticket, position_id, 0
    )
    _ = group_bytes
    return _read_buffer(
        _lib.mt5bridge_query_history_orders,
        _lib.mt5bridge_history_order_buffer_data,
        _lib.mt5bridge_history_order_buffer_size,
        _lib.mt5bridge_history_order_buffer_free,
        request,
        Mt5OrderSnapshot,
    )


def history_deals(from_msc: int, to_msc: int, group: str | None = None,
                  deal_ticket: int = 0, order_ticket: int = 0,
                  position_id: int = 0):
    """Return typed history-deal snapshots for an inclusive UTC range."""
    group_bytes, group_ptr = _utf8(group)
    request = Mt5HistoryDealsRequest(
        from_msc, to_msc, group_ptr, deal_ticket, order_ticket, position_id, 0
    )
    _ = group_bytes
    return _read_buffer(
        _lib.mt5bridge_query_history_deals,
        _lib.mt5bridge_deal_buffer_data,
        _lib.mt5bridge_deal_buffer_size,
        _lib.mt5bridge_deal_buffer_free,
        request,
        Mt5DealSnapshot,
    )


## \brief Executes a control-plane request and copies the DLL-owned response.
#  \param request JSON-compatible request dictionary.
#  \return UTF-8 JSON response as a Python string.
def _eval(request: dict) -> str:
    """Send *request* to the bridge and return the JSON response string."""
    request_json = json.dumps(request).encode("utf-8")
    response = c_void_p()
    _check_error(_lib.mt5bridge_eval_json(request_json, byref(response)))
    if not response.value:
        err = _lib.mt5bridge_last_error()
        msg = err.decode("utf-8") if err else "unknown error"
        raise RuntimeError(msg)
    try:
        return ctypes.string_at(response.value).decode("utf-8")
    finally:
        _lib.mt5bridge_free(response)


## \brief Returns the latest M1 bars as JSON.
#  \param symbol MetaTrader symbol name.
#  \param count Maximum number of requested bars.
#  \return UTF-8 JSON array returned by the bridge.
def get_m1_bars_json(symbol: str, count: int) -> str:
    """Return the latest *count* M1 bars for *symbol* as a JSON string."""
    return _eval({"method": "get_m1_bars", "symbol": symbol, "count": count})
