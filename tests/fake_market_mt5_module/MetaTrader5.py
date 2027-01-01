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
_repair_failures = {"REPAIR": 1, "EXHAUST": 3}
_epoch = 0
_rewrite_phase = 0
_requested = _visible = "WAIT"
_past_first = False
_second = None
_last = (1, "success")


def initialize():
    Path(os.environ["MT5BRIDGE_FAKE_SESSION"], f"fake-session-{os.getpid()}").write_text(
        "market-only", encoding="ascii")
    return True


def shutdown():
    return True


def last_error():
    return _last


def terminal_info():
    return {"connected": True}


def symbol_info(symbol):
    global _requested, _second
    if symbol in ("SEED", "TRIM", "RESTORE", "HIDE"):
        _requested = symbol
        if symbol == "RESTORE" and _second is None:
            _second = time.time_ns() // 1_000_000
    if symbol == "BAD":
        return None
    return dict(name=symbol, trade_mode=1, trade_exemode=2, order_mode=127,
                filling_mode=3, visible=True, select=True)


def positions_get():
    return ()


def orders_get():
    return ()


def symbol_info_tick(symbol):
    global _visible
    # Apply the test's next image only between complete forward/tail pairs.
    if symbol == "SHARED":
        _visible = _requested
    return _heads.get(symbol)


def copy_ticks_from(symbol, when, count, flags):
    global _last, _epoch, _rewrite_phase, _past_first
    _last = (1, "success")
    lower = round(when.timestamp() * 1000)
    start = _since.setdefault(symbol, lower)
    now = time.time_ns() // 1_000_000
    if symbol == "RESUME":
        # A known grid and a stable price sequence across fresh interpreter processes.
        origin = Path(os.environ["MT5BRIDGE_FAKE_SESSION"], "grid.txt")
        if not origin.exists():
            origin.write_text(str(lower - 160), encoding="ascii")
        start = int(origin.read_text(encoding="ascii"))
        if not 0 <= now - start <= 60_000:
            raise RuntimeError("expired grid fixture")
    if symbol == "SHARED":
        if _visible == "WAIT":
            return np.empty(0, dtype=_dtype)
        if _visible == "TRIM" and lower > start:
            _past_first = True
        n = 1 if _visible == "TRIM" and _past_first else 3 if _visible == "RESTORE" else 2
    elif symbol == "GROW":
        _rewrite_phase = 1
        n = 1
    elif symbol == "DROP":
        _rewrite_phase = 2
        n = 1
    elif symbol == "REWRITE":
        if _rewrite_phase == 1 and count >= 65536 and lower == start + 80:
            # Only the historical confirmation loses the last live bucket.
            return np.empty(0, dtype=_dtype)
        n = 2 if not _rewrite_phase else 3
    elif symbol == "RESET":
        if _epoch < 2:
            _epoch = 2
            _last = (-10004, "No IPC connection")
            return None
        n = 1
    elif symbol == "ADVANCE":
        _epoch = max(_epoch, 1)
        n = 1
    elif symbol == "SLOWPUMP":
        n = _epoch + 1
    elif symbol in _repair_failures:
        # Only the historical request starts before subscription. Inject
        # a reconnect or exhaust retries, then release one more live tick.
        if lower < start and _repair_failures[symbol]:
            _last = (-10004, "No IPC connection")
            _repair_failures[symbol] -= 1
            return None
        start -= 40
        n = 2 if _repair_failures[symbol] else 3
    elif symbol in ("QUIET", "BAD"):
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
    if symbol == "SHARED":
        ticks["time_msc"] = [start, start, _second][:n]
    ticks["time"] = ticks["time_msc"] // 1000
    ticks["bid"] = 1.10 + np.arange(n) * .00001
    ticks["ask"] = ticks["bid"] + .00010
    ticks["flags"] = 6
    if symbol == "SHARED" and n >= 2:
        ticks[1] = ticks[0]
    if symbol == "REWRITE" and _rewrite_phase == 2:
        ticks = ticks[1:]  # Remove a row earlier than the saved cursor.
    _heads[symbol] = {k: ticks[-1][k].item() for k in _dtype.names}
    return ticks[ticks["time_msc"] >= lower][:count].copy()


def copy_rates_range(symbol, timeframe, start, end):
    """Stable images on repeated calls; caller selects only the next fixture state."""
    global _last
    _last = (1, "success")
    dtype = np.dtype([("time", "<i8"), ("open", "<f8"), ("high", "<f8"),
                      ("low", "<f8"), ("close", "<f8"), ("tick_volume", "<i8"),
                      ("spread", "<i4"), ("real_volume", "<i8")])
    mode = Path(os.environ["MT5BRIDGE_FAKE_SESSION"], "bars").read_text()
    if mode == "timeout":
        _last = (4403, "history timeout")
        return None
    times = np.arange(int(start.timestamp()), int(end.timestamp()) + 1, timeframe * 60)
    if mode == "short":
        times = times[:-1]
    if mode == "hole":
        times = times[[0, -1]]
    rows = np.zeros(len(times), dtype=dtype)
    rows["time"] = times
    rows["open"] = rows["high"] = rows["low"] = rows["close"] = 1.1
    rows["tick_volume"] = 10 if mode == "initial" else 11
    if mode == "revision":
        rows[0]["real_volume"] = 77
    return rows
