"""Synthetic, read-only market with a quiet symbol, a future head and a burst."""
import os
import time
from pathlib import Path

import numpy as np

COPY_TICKS_ALL = 3
_dtype = np.dtype([("time", "<i8"), ("time_msc", "<i8"), ("bid", "<f8"),
                   ("ask", "<f8"), ("last", "<f8"), ("volume", "<u8"),
                   ("volume_real", "<f8"), ("flags", "<u4")])
_since = {}
_heads = {}


def initialize():
    Path(os.environ["MT5BRIDGE_FAKE_SESSION"], f"fake-session-{os.getpid()}").write_text(
        "market-only", encoding="ascii")
    return True


def shutdown():
    return True


def last_error():
    return 1, "success"


def terminal_info():
    return {"connected": True}


def symbol_info(symbol):
    if symbol == "BAD":
        return None
    return dict(name=symbol, trade_mode=1, trade_exemode=2, order_mode=127,
                filling_mode=3, visible=True, select=True)


def positions_get():
    return ()


def orders_get():
    return ()


def symbol_info_tick(symbol):
    return _heads.get(symbol)


def copy_ticks_from(symbol, when, count, flags):
    lower = round(when.timestamp() * 1000)
    start = _since.setdefault(symbol, lower)
    now = time.time_ns() // 1_000_000
    if symbol in ("QUIET", "BAD"):
        n = 1
    elif symbol == "BURST":
        n = 8
    elif symbol == "AHEAD":
        start += 7_200_000
        n = 1
    else:
        n = max(1, (now - start) // 40 + 1)
    ticks = np.zeros(n, dtype=_dtype)
    ticks["time_msc"] = start if symbol == "BURST" else start + np.arange(n) * 40
    ticks["time"] = ticks["time_msc"] // 1000
    ticks["bid"] = 1.10 + np.arange(n) * .00001
    ticks["ask"] = ticks["bid"] + .00010
    ticks["flags"] = 6
    _heads[symbol] = {k: ticks[-1][k].item() for k in _dtype.names}
    return ticks[ticks["time_msc"] >= lower][:count].copy()
