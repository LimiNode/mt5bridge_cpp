## \file demo_market.py
## \brief Private ctypes view of ABI 8 observations for managed_demo_smoke.
"""Read-only DLL calls for the supervised smoke example, not a second trading interface."""

import ctypes as ct
from ctypes import (POINTER, c_char, c_char_p, c_double, c_int, c_int32, c_int64,
                    c_size_t, c_uint8, c_uint32, c_uint64, c_void_p)
import json
import time


class Account(ct.Structure):
    """Mt5AccountInfo, including presence bits for the selected account."""
    _fields_ = [
        ("server", c_char * 128), ("currency", c_char * 16), ("login", c_uint64),
        ("margin_mode", c_int32), ("trade_mode", c_int32), ("leverage", c_int32),
        ("trade_allowed", c_uint8), ("trade_expert", c_uint8), ("fifo_close", c_uint8),
        ("hedge_allowed", c_uint8), ("balance", c_double), ("equity", c_double),
        ("known_fields", c_uint64)]


class SymbolRequest(ct.Structure):
    """Mt5SymbolRequest for the one approved symbol."""
    _fields_ = [("name", c_char_p), ("reserved", c_uint32)]


class Symbol(ct.Structure):
    """Mt5SymbolCapabilities; use only fields with known presence."""
    _fields_ = [
        ("name", c_char * 64), ("trade_mode", c_uint32), ("trade_exemode", c_uint32),
        ("order_mode", c_uint32), ("filling_mode", c_uint32), ("expiration_mode", c_uint32),
        ("order_gtc_mode", c_uint32), ("trade_stops_level", c_int32),
        ("trade_freeze_level", c_int32), ("closeby_allowed", c_uint32),
        ("visible", c_uint32), ("selected", c_uint32), ("volume_min", c_double),
        ("volume_max", c_double), ("volume_step", c_double), ("volume_limit", c_double),
        ("trade_tick_size", c_double), ("point", c_double), ("known_fields", c_uint64)]


class Tick(ct.Structure):
    """Mt5Tick copied before returning from an event callback."""
    _fields_ = [("time_msc", c_int64), ("bid", c_double), ("ask", c_double),
                ("last", c_double), ("volume", c_uint64), ("volume_real", c_double),
                ("flags", c_uint32), ("reserved", c_uint32)]


class Source(ct.Structure):
    """Mt5TickSourceRequest, zero flags for all ticks."""
    _fields_ = [("symbol", c_char_p), ("flags", c_uint32), ("reserved", c_uint32)]


class Request(ct.Structure):
    """Mt5SubscriptionRequest for a single physical feed."""
    _fields_ = [("sources", POINTER(Source)), ("count", c_size_t),
                ("interval_ms", c_uint32), ("max_batch", c_uint32), ("capacity", c_uint32),
                ("delivery", c_uint32), ("stale_after", c_uint32), ("reserved", c_uint32 * 2)]


class Handle(ct.Structure):
    """Mt5SubscriptionHandle owned by the sending session."""
    _fields_ = [("generation", c_uint64), ("id", c_uint64)]


class Event(ct.Structure):
    """Mt5SubscriptionEvent with borrowed tick storage."""
    _fields_ = [("type", c_uint32), ("status", c_uint32), ("handle", Handle),
                ("sequence", c_uint64), ("source_index", c_uint32), ("ticks", POINTER(Tick)),
                ("count", c_size_t), ("dropped", c_uint64), ("gap", c_uint32),
                ("begin", c_int64), ("end", c_int64), ("snapshot", c_void_p)]


class Diagnostics(ct.Structure):
    """Mt5SubscriptionDiagnostics; negative lag is not a fresh quote."""
    _fields_ = [("error", c_int32), ("reconnects", c_uint32), ("failures", c_uint32),
                ("lag_ms", c_int64), ("duration_us", c_uint64), ("rewrites", c_uint32),
                ("gap", c_uint32), ("status", c_uint32)]


Callback = ct.CFUNCTYPE(c_int, POINTER(Event), c_void_p)
TICKS, STATUS, GAP = 0, 1, 2
STARTING, READY = 0, 1
# account.h: server/login, DEMO, terminal and expert trade permissions.
ACCOUNT_REQUIRED = (1 << 0) | (1 << 2) | (1 << 4) | (1 << 6) | (1 << 7)
# symbol.h: trade, order, execution and filling modes, volume limits.
SYMBOL_REQUIRED = 0xF | (1 << 11)


def utc_ms():
    """Match the DLL's precise UTC, not CPython 3.11's coarse Windows clock."""
    stamp = c_uint64()
    ct.windll.kernel32.GetSystemTimePreciseAsFileTime(ct.byref(stamp))
    return stamp.value // 10_000 - 11_644_473_600_000


class DemoMarket:
    """One reader for the entire sending session. A gap permanently disarms it."""

    def __init__(self, bridge, symbol):
        self.bridge = bridge
        lib = self.lib = bridge._lib
        for record, size in ((Account, 192), (SymbolRequest, 16), (Symbol, 168),
                             (Source, 16), (Tick, 56), (Request, 48), (Handle, 16),
                             (Event, 96), (Diagnostics, 48)):
            if ct.sizeof(record) != size:
                raise RuntimeError(f"ABI 8 layout mismatch: {record.__name__}")
        lib.mt5bridge_account_info.argtypes = [POINTER(Account)]
        lib.mt5bridge_symbol_capabilities.argtypes = [POINTER(SymbolRequest), POINTER(Symbol)]
        lib.mt5bridge_subscribe_ticks.argtypes = [POINTER(Request), POINTER(Handle)]
        lib.mt5bridge_process_events.argtypes = [c_size_t, Callback, c_void_p]
        lib.mt5bridge_subscription_source_diagnostics.argtypes = [Handle, c_uint32, POINTER(Diagnostics)]
        lib.mt5bridge_unsubscribe.argtypes = [Handle]
        self.symbol = symbol.encode()
        self.handle = Handle()
        self.latest = None
        self.conflicting_prices = False
        self.blocked = None

    def __enter__(self):
        """Start the one reader before admitting OPEN."""
        source = Source(self.symbol, 0, 0)
        request = Request(ct.pointer(source), 1, 50, 128, 32)
        self.bridge._check_error(self.lib.mt5bridge_subscribe_ticks(ct.byref(request), ct.byref(self.handle)))
        return self

    def __exit__(self, *_):
        """Stop the reader even if admission or reconciliation fails."""
        self.bridge._check_error(self.lib.mt5bridge_unsubscribe(self.handle))

    def capabilities(self):
        """Use the DLL lane, not direct Python MT5 calls concurrent with the poller."""
        account, symbol = Account(), Symbol()
        terminal = json.loads(self.bridge._eval({"method": "terminal_info"}))
        self.bridge._check_error(self.lib.mt5bridge_symbol_capabilities(
            ct.byref(SymbolRequest(self.symbol, 0)), ct.byref(symbol)))
        self.bridge._check_error(self.lib.mt5bridge_account_info(ct.byref(account)))
        if (account.known_fields & ACCOUNT_REQUIRED != ACCOUNT_REQUIRED or
                symbol.known_fields & SYMBOL_REQUIRED != SYMBOL_REQUIRED):
            raise RuntimeError("incomplete account or symbol capabilities")
        return (dict(server=account.server.decode(), login=account.login, trade_mode=account.trade_mode,
                     trade_allowed=account.trade_allowed == 1, trade_expert=account.trade_expert == 1),
                terminal,
                dict(name=symbol.name.decode(), trade_mode=symbol.trade_mode,
                     trade_exemode=symbol.trade_exemode, order_mode=symbol.order_mode,
                     filling_mode=symbol.filling_mode, volume_min=symbol.volume_min,
                     volume_max=symbol.volume_max, volume_step=symbol.volume_step))

    def _diagnostics(self):
        state = Diagnostics()
        self.bridge._check_error(self.lib.mt5bridge_subscription_source_diagnostics(
            self.handle, 0, ct.byref(state)))
        return state

    def _receive(self, pointer, _):
        # Do not let ctypes swallow callback exceptions and leave an old quote usable.
        try:
            event = pointer.contents
            if (event.handle.generation, event.handle.id) != (self.handle.generation, self.handle.id):
                self.blocked = "unexpected subscription"
            elif event.type == GAP or event.gap or event.dropped:
                self.blocked = "GAP"
            elif event.type == STATUS:
                if event.status not in (STARTING, READY):
                    self.blocked = "source interrupted"
                elif self._diagnostics().lag_ms == -2:
                    # STATUS retains the clock warning for this reader's turn,
                    # even if a later head is already good.
                    self.blocked = "source time uncertain"
            elif event.type == TICKS and event.ticks and event.count:
                for i in range(event.count):
                    tick = event.ticks[i]
                    if self.latest is None or tick.time_msc > self.latest.time_msc:
                        self.conflicting_prices = False
                    elif tick.time_msc < self.latest.time_msc:
                        continue
                    elif (tick.bid, tick.ask) != (self.latest.bid, self.latest.ask):
                        self.conflicting_prices = True
                    self.latest = Tick.from_buffer_copy(tick)
            else:
                self.blocked = "invalid market event"
        except Exception:
            self.blocked = "unreadable market event"
        return 0

    def sample(self):
        """A missing head never certifies a previously delivered row."""
        limit = 128
        count = self.lib.mt5bridge_process_events(limit, Callback(self._receive), None)
        if count < 0 or self.blocked:
            raise RuntimeError(self.blocked or "market pump failed")
        state = self._diagnostics()
        if state.gap or state.rewrites:
            raise RuntimeError("source GAP")
        if state.lag_ms == -2:
            raise RuntimeError("source time uncertain")
        if state.error or state.failures or state.reconnects or state.status not in (STARTING, READY):
            raise RuntimeError("source interrupted")
        if (count < limit and not self.conflicting_prices and
                state.status == READY and 0 <= state.lag_ms <= 2_000):
            return self.latest
        return None

    def wait_new(self, seconds):
        """Demand a post-gate timestamp, including after a proved OPEN."""
        start = utc_ms()
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            tick = self.sample()
            if tick is not None and tick.time_msc > start:
                return start
            time.sleep(.025)
        raise RuntimeError("no new confirmed quote; use --observe, never resend")
