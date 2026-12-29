"""Read-only, anonymized DEMO comparison. No account selection or trading calls."""
import argparse
import ctypes as c
import datetime as dt
import json
import os
from pathlib import Path
import sys
import time

import MetaTrader5 as mt

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / "python"), str(ROOT / "tests")]
import test_fake_mt5_runtime as types  # ctypes layouts only; never install a fake

TICK = "time_msc bid ask last volume volume_real flags".split()
RATE = "time open high low close tick_volume spread real_volume".split()


def clocks():
    return [time.time_ns(), time.perf_counter_ns()]


def emit(label, **fields):
    print(json.dumps(dict(label=label, **fields), allow_nan=False), flush=True)


def timed(label, call, *args, **kwargs):
    before = clocks()
    try:
        return call(*args, **kwargs)
    finally:
        emit(label, before=before, after=clocks())


def utc(ms):
    return dt.datetime.fromtimestamp(ms / 1000, tz=dt.timezone.utc)


def key(row, fields):
    if hasattr(row, fields[0]):
        return [getattr(row, field) for field in fields]
    return [row[field].item() for field in fields]


def identity():
    account = timed("account_info", mt.account_info)
    terminal = timed("terminal_info", mt.terminal_info)
    if not (terminal and terminal.connected and account and
            account.trade_mode == mt.ACCOUNT_TRADE_MODE_DEMO):
        raise SystemExit("Require an already connected DEMO account")
    return account.login, account.server, terminal.path


def dll_rows(dll, symbol, start, end, frame=0):
    """Use only the existing buffer ABI and matching release functions."""
    kind = "rate" if frame else "tick"
    record = types.Mt5Rate if frame else types.Mt5Tick
    request = types.Mt5RatesRequest if frame else types.Mt5TicksRequest
    data = getattr(dll, f"mt5bridge_{kind}_buffer_data")
    data.argtypes = [c.c_void_p]
    data.restype = c.POINTER(record)
    result = c.c_void_p()
    query = request(symbol.encode(), start, end, frame, 0)
    status = timed(f"dll.{kind}", getattr(dll, f"mt5bridge_query_{kind}s"),
                   c.byref(query), c.byref(result))
    if status or not result:
        return None
    try:
        count = getattr(dll, f"mt5bridge_{kind}_buffer_size")(result)
        pointer = data(result)
        return [key(pointer[i], RATE if frame else TICK) for i in range(count)]
    finally:
        getattr(dll, f"mt5bridge_{kind}_buffer_free")(result)


def compare(dll, symbol):
    head = timed(symbol + ".symbol_info_tick", mt.symbol_info_tick, symbol)
    if not head:
        emit("missing head", symbol=symbol)
        return
    target = key(head, TICK)
    now = time.time_ns() // 1_000_000
    emit("head", symbol=symbol, sec=head.time, tick=target, offset_ms=head.time_msc - now)
    for basis, anchor in (("host", now), ("source", head.time_msc)):
        # Python converts datetimes to seconds. Widen, then clip to the exact ms.
        start, end = anchor - 10_000, anchor
        lower = utc(start // 1000 * 1000)
        upper = utc((end // 1000 + 1) * 1000)
        for tag, fn, args in (
            ("from", mt.copy_ticks_from, (symbol, lower, 4096, mt.COPY_TICKS_ALL)),
            ("range", mt.copy_ticks_range, (symbol, lower, upper, mt.COPY_TICKS_ALL)),
            ("dll", dll_rows, (dll, symbol, start, end)),
        ):
            rows = timed(symbol + "." + tag, fn, *args)
            if rows is None:
                emit("unavailable", symbol=symbol, method=tag, basis=basis)
                continue
            ticks = rows if tag == "dll" else [key(row, TICK) for row in rows]
            clip = [row for row in ticks if start <= row[0] <= end]
            emit("range", symbol=symbol, basis=basis, method=tag, interval=[start, end],
                 rows=len(clip), raw=len(rows), hits=clip.count(target),
                 end=clip[-1] if clip else None, raw_hits=ticks.count(target))
        for frame in (1, 5):
            at = anchor // (60_000 * frame) * (60_000 * frame)
            start = at - 2 * frame * 60_000
            raw = timed(symbol + ".rates", mt.copy_rates_range, symbol, frame, utc(start), utc(at))
            converted = dll_rows(dll, symbol, start, at, frame)
            bars = None if raw is None else [key(row, RATE) for row in raw]
            emit("bars", symbol=symbol, basis=basis, minutes=frame, terminal=bars,
                 dll=converted, match=bars is not None and bars == converted)
    after = timed(symbol + ".after", mt.symbol_info_tick, symbol)
    emit("changed", symbol=symbol, new=key(after, TICK) if after else None,
         changed=not after or target != key(after, TICK))


def executions(bridge):
    """Tie existing executions to their order and position, without logging identifiers."""
    end = time.time_ns() // 1_000_000 + 86_400_000
    start = end - 90 * 86_400_000
    orders = timed("orders.range", mt.history_orders_get, utc(start), utc(end))
    deals = timed("deals.range", mt.history_deals_get, utc(start), utc(end))
    dll_orders = timed("dll.orders", bridge.history_orders, start, end)
    dll_deals = timed("dll.deals", bridge.history_deals, start, end)
    trades = [d for d in deals or () if d.type in (mt.DEAL_TYPE_BUY, mt.DEAL_TYPE_SELL)]
    emit("execution_sample", from_ms=start, to_ms=end, orders=None if orders is None else len(orders),
         deals=None if deals is None else len(deals), trading_deals=len(trades),
         dll_counts=[len(dll_orders), len(dll_deals)])
    for d in trades[-3:]:
        def times(orders, deals):
            order = next((o for o in orders or () if o.ticket == d.order), None)
            deal = next((v for v in deals or () if v.ticket == d.ticket), None)
            return ([order.time_setup_msc, order.time_done_msc] if order else [None, None]) + [
                deal.time_msc if deal else None]

        # Python "ticket" in deals_get refers to an ORDER ticket.
        emit("execution", py=times(orders, deals), dll=times(dll_orders, dll_deals),
             py_ticket=times(timed("orders.ticket", mt.history_orders_get, ticket=d.order),
                             timed("deals.ticket", mt.history_deals_get, ticket=d.order)),
             py_position=times(timed("orders.position", mt.history_orders_get, position=d.position_id),
                               timed("deals.position", mt.history_deals_get, position=d.position_id)),
             dll_ticket=times(timed("dll.orders.ticket", bridge.history_orders, start, end, order_ticket=d.order),
                              timed("dll.deals.ticket", bridge.history_deals, start, end, order_ticket=d.order)),
             dll_position=times(timed("dll.orders.position", bridge.history_orders, start, end, position_id=d.position_id),
                                timed("dll.deals.position", bridge.history_deals, start, end, position_id=d.position_id)))


def listen(dll, symbols):
    source = (types.Mt5TickSourceRequest * len(symbols))(
        *(types.Mt5TickSourceRequest(symbol.encode(), 0, 0) for symbol in symbols))
    handle = types.Mt5SubscriptionHandle()
    req = types.Mt5SubscriptionRequest(source, len(symbols), 250, 128, 128, 0, 0, (0, 0))
    direct_read = mt.copy_ticks_from
    direct_head = mt.symbol_info_tick

    def measured_head(symbol):
        row = timed(symbol + ".poll_head", direct_head, symbol)
        emit("poll_head", symbol=symbol, tick=key(row, TICK) if row else None)
        return row

    def measured_read(symbol, when, count, flags):
        before = clocks()
        rows = direct_read(symbol, when, count, flags)
        after = clocks()
        emit("poll", symbol=symbol, before=before, after=after, from_ms=round(when.timestamp()*1000),
             n=None if rows is None else len(rows),
             first=key(rows[0], TICK) if rows is not None and len(rows) else None,
             last=key(rows[-1], TICK) if rows is not None and len(rows) else None)
        return rows

    mt.copy_ticks_from = measured_read
    mt.symbol_info_tick = measured_head
    if dll.mt5bridge_subscribe_ticks(c.byref(req), c.byref(handle)):
        raise SystemExit("subscription refused")
    samples = [[] for _ in symbols]

    @types.FakeMt5RuntimeTests.event_callback_type
    def callback(event, user):
        data = event.contents
        i = data.source_index
        if data.type == types.MT5_SUBSCRIPTION_TICK_BATCH:
            ticks = c.cast(data.ticks, c.POINTER(types.Mt5Tick))
            samples[i].extend(key(ticks[j], TICK) for j in range(data.count))
        emit("callback", symbol=symbols[i], clock=clocks(), kind=data.type, n=data.count,
             status=data.status, gap=data.gap_reason)
        return 0

    try:
        until = time.perf_counter() + 6
        while time.perf_counter() < until:
            if dll.mt5bridge_process_events(128, callback, None) < 0:
                raise SystemExit("pump failed")
            time.sleep(.025)
        for i, symbol in enumerate(symbols):
            d = types.Mt5SubscriptionDiagnostics()
            if dll.mt5bridge_subscription_source_diagnostics(handle, i, c.byref(d)):
                raise SystemExit("missing source diagnostics")
            emit("stream", symbol=symbol, status=d.status, lag_ms=d.history_lag_ms,
                 error=d.last_mt5_error, received=len(samples[i]), last=samples[i][-1:] or None)
    finally:
        dll.mt5bridge_unsubscribe(handle)
        mt.copy_ticks_from = direct_read
        mt.symbol_info_tick = direct_head
    for symbol, events in zip(symbols, samples):
        if not events:
            continue
        target = events[-1]
        stamp = target[0]
        rows = dll_rows(dll, symbol, stamp, stamp)
        lower, upper = utc(stamp // 1000 * 1000), utc((stamp // 1000 + 1) * 1000)
        raw = timed("callback.range", mt.copy_ticks_range, symbol, lower, upper, mt.COPY_TICKS_ALL)
        page = timed("callback.from", mt.copy_ticks_from, symbol, lower, 4096, mt.COPY_TICKS_ALL)
        emit("callback_match", symbol=symbol, tick=target, callbacks=events.count(target),
             dll=rows.count(target) if rows is not None else None,
             py_range=None if raw is None else sum(key(r, TICK) == target for r in raw),
             py_from=None if page is None else sum(key(r, TICK) == target for r in page))
    return samples


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--terminal", required=True, type=Path)
    parser.add_argument("--dll", required=True, type=Path)
    parser.add_argument("symbols", nargs="+")
    args = parser.parse_args()
    if not sys.flags.isolated or not args.terminal.is_file() or not args.dll.is_file():
        raise SystemExit("Use isolated Python and trusted absolute paths")
    os.environ["MT5BRIDGE_DLL"] = str(args.dll.resolve())
    import mt5bridge_py as bridge
    types.FakeMt5RuntimeTests.setUpClass()
    dll = types.FakeMt5RuntimeTests.module
    if not timed("initialize", mt.initialize, str(args.terminal.resolve()), timeout=8000):
        raise SystemExit("terminal unavailable")
    try:
        original = identity()
        if Path(original[2]).resolve() != args.terminal.resolve().parent:
            raise SystemExit("unexpected terminal")
        emit("environment", python=sys.version.split()[0], package=mt.__version__,
             terminal=timed("version", mt.version), zone=dt.datetime.now().astimezone().strftime("%z"))
        bridge.init(sys.base_prefix)
        try:
            if identity() != original:
                raise SystemExit("identity changed")
            for s in args.symbols:
                info = timed("symbol_info", mt.symbol_info, s)
                if info is None or not info.visible:
                    raise SystemExit("choose visible symbols")
                compare(dll, s)
            executions(bridge)
            if identity() != original:
                raise SystemExit("identity changed")
            samples = listen(dll, args.symbols)
            if identity() != original:
                raise SystemExit("identity changed; discard this run")
        finally:
            bridge.shutdown()
        emit("summary", received=list(map(len, samples)))
    finally:
        mt.shutdown()


if __name__ == "__main__":
    main()
