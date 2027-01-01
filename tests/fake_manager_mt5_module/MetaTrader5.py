"""File-backed fake terminal for the manager's ordinary embedded Python path."""

import json
import os
import time
from collections import namedtuple
from decimal import Decimal
from pathlib import Path


_root = Path(os.environ["MT5BRIDGE_FAKE_SESSION"])
_file = _root / "broker.json"
_scenario = os.environ.get("MT5BRIDGE_FAKE_SCENARIO", "ok")
_mode = int(os.environ.get("MT5BRIDGE_FAKE_MODE", 2))
_ticks = 0
_probes = 0
_deal_reads = 0
_demo = os.environ.get("MT5BRIDGE_FAKE_DEMO") == "1"
_tape = []
_rewritten = False
_status = (1, "success")
FAKE_SESSION_ONLY = True
_book = (json.loads(_file.read_text(encoding="utf-8")) if _file.exists() else
         dict(requests=[], positions=[], orders=[], history=[], deals=[]))


def _save():
    """Publish a complete broker image before returning or terminating the child."""
    temp = _file.with_suffix(".tmp")
    try:
        with temp.open("w", encoding="utf-8") as stream:
            json.dump(_book, stream, allow_nan=False)
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(temp, _file)
    except OSError as error:
        # The transport deliberately normalizes Python exceptions. Preserve the
        # original file error in the isolated child trace without retrying it.
        if os.environ.get("MT5BRIDGE_TRACE_EXECUTION"):
            message = (f"fake broker write failed: {type(error).__name__} "
                       f"errno={error.errno} winerror={getattr(error, 'winerror', None)}\n")
            os.write(2, message.encode("ascii"))
        raise


def initialize(*args, **kwargs):
    (_root / f"fake-session-{os.getpid()}").write_text("test-only", encoding="ascii")
    return True


def shutdown():
    if _scenario == "sequential":
        (_root / "reads.txt").write_text(str(_deal_reads), encoding="ascii")
    if _scenario == "shutdown-error" and not (_root / "shutdown.called").exists():
        (_root / "shutdown.called").touch()
        raise RuntimeError("forced shutdown failure")


def configure(name):
    """Change one observed fact after journal preparation."""
    global _scenario, _book
    _scenario = name
    if name in ("vanish-cancel", "vanish-expire"):
        _first_execution()
    elif name == "restore-fill":
        _book = json.loads((_root / "complete.json").read_text(encoding="utf-8"))
        _save()


def account_info():
    global _probes
    if _scenario == "transport-account" and _ticks == 2:
        _probes += 1
    delayed = {"slow-admission": (2, 1.2), "slow-transport": (5, 2.2), "aging-quote": (5, 0.75),
               "blocked-remove": (2, 1.2)}
    if _scenario in delayed and _ticks == (4 if _scenario == "blocked-remove" else 2):
        _probes += 1
        probe, delay = delayed[_scenario]
        if _probes == probe:
            (_root / "delayed").touch()
            time.sleep(delay)
    changed = (_scenario == "account" or (_scenario == "transport-account" and _probes == 5)
               or (_scenario == "switched" and bool(_tape)))
    return dict(server="Manager-Demo", login=111 if changed else 424242,
                currency="USD", balance=1000.0, equity=1000.0,
                margin_mode=0 if _scenario == "netting" else 2,
                trade_mode=2 if _scenario == "real" else 1 if _scenario == "contest" else 0,
                trade_allowed=_scenario != "denied", trade_expert=True,
                fifo_close=False, hedge_allowed=True, leverage=100)


def terminal_info():
    return dict(connected=True, trade_allowed=True, tradeapi_disabled=False)


def symbol_info(symbol):
    if _scenario == "quarter":
        return dict(name=symbol, trade_mode=4, trade_exemode=2, order_mode=127,
                    filling_mode=3, volume_min=0.25, volume_max=100.0,
                    volume_step=0.25, volume_limit=0.0)
    trade_mode = {"disabled": 0, "close-only": 3}.get(
        _scenario, int(os.environ.get("MT5BRIDGE_FAKE_TRADE_MODE", 4)))
    smaller = _scenario == "millilot" or (_scenario == "minimum-after" and bool(_book["requests"]))
    return dict(name=symbol if _scenario != "wrong-symbol" else "OTHER", trade_mode=trade_mode,
                trade_exemode=2 if _scenario == "market" else _mode, order_mode=127,
                filling_mode=1 if _scenario == "filling" else (0 if _mode in (0, 1) else 3),
                volume_min=0.02 if _scenario == "minimum" else 0.001 if smaller else 0.01,
                volume_max=100.0, volume_step=0.001 if smaller or _scenario == "step" else 0.01,
                volume_limit=0.0)


def symbol_info_tick(symbol):
    global _ticks, _status
    _ticks += 1
    allowed = ("EURUSD", "GBPUSD") if _scenario == "sequential" else ("EURUSD",)
    if symbol not in allowed or _scenario == "missing-tick":
        return None
    offset = {"future": 60_000, "stale": -60_000, "aging-quote": -1400,
              "ahead": 7_200_000, "behind": -7_200_000}.get(_scenario, 0)
    bid = 1.21 if _scenario == "crossed" else 1.19
    ask = {"price": 1.201, "nan": float("nan")}.get(_scenario, 1.2)
    quote = dict(bid=bid, ask=ask, time_msc=time.time_ns() // 1_000_000 + offset)
    if _demo:
        _status = (-1, "failed") if _scenario == "head-error" else (1, "success")
        if _tape:
            quote["time_msc"] = _tape[-1]
            if _scenario == "clock-after" and _book["requests"]:
                quote["time_msc"] += 7_200_000
        if _scenario == "unknown-time":
            quote["time_msc"] = 0
        quote.update(last=0.0, volume=0, volume_real=0.0,
                     flags=6 if _tape and _scenario == "unmatched-head" else 2)
    return quote


if _demo:
    import numpy as np

    COPY_TICKS_ALL = -1

    def last_error():
        return _status

    def copy_ticks_from(symbol, when, count, flags):
        """Only the isolated DEMO harness consumes this inclusive fake tape."""
        global _status, _rewritten
        if symbol != "EURUSD":
            raise ValueError("unexpected market reader")
        if _scenario == "lost-after" and _book["requests"]:
            _status = (-1, "source lost")
            return None
        lower = round(when.timestamp() * 1000)
        # In gate tests only the driver advances the tape between inventory checks.
        if not _tape and _scenario != "gate":
            _tape.append(lower)
        elif _scenario != "gate":
            if not _rewritten and (_scenario == "gap" or
                                   (_scenario == "gap-after" and _book["requests"])):
                _tape.clear()  # withdraw once, then resume normally
                _rewritten = True
            now = time.time_ns() // 1_000_000 - 10
            if not _tape or now > _tape[-1] + 25:
                _tape.append(now)
        _status = (1, "success")
        ask = 1.201 if _scenario == "price" else 1.2
        return np.array([(t // 1000, 1.19, ask, 0., 0, t, 2, 0.) for t in _tape if t >= lower][:count],
                        dtype=[("time", "<i8"), ("bid", "<f8"), ("ask", "<f8"), ("last", "<f8"),
                               ("volume", "<u8"), ("time_msc", "<i8"), ("flags", "<u4"),
                               ("volume_real", "<f8")])


def _position(identity, side, volume, now, symbol):
    return dict(ticket=identity + 100, identifier=identity, type=side, symbol=symbol,
                volume=volume, magic=0, reason=0, price_open=1.2, price_current=1.2,
                sl=0.0, tp=0.0, profit=0.0, swap=0.0, time_msc=now,
                time_update_msc=now, comment="")


def positions_get():
    if _scenario == "type-missing":
        return [{key: value for key, value in row.items() if key != "type"}
                for row in _book["positions"]]
    if _scenario == "first":
        return [dict(row, volume=0.01) for row in _book["positions"]]
    if _scenario == "ticket":
        return [dict(row, ticket=row["ticket"] + 777) for row in _book["positions"]]
    if _scenario == "external":
        return [dict(row, volume=0.04) for row in _book["positions"]]
    if _scenario == "mixed":
        return _book["positions"] + [_position(555, 1, 0.01, 1700000000000, "EURUSD")]
    if _scenario == "exposure":
        return [_position(555, 1, 0.01, 1700000000000, "EURUSD")]
    return _book["positions"]


def positions_total():
    return len(positions_get())


def orders_get():
    if _scenario in ("refused-remove", "uncertain-remove", "blocked-remove", "aged-return") and (
            _book["orders"] and (_root / "fill.now").exists()):
        (_root / "fill.now").unlink()
        _late_fill(0.01)
    if _scenario == "wrong-order":
        return [dict(row, ticket=row["ticket"] + 1) for row in _book["orders"]]
    if _scenario == "wrong-rest":
        return [dict(row, volume_current=0.01) for row in _book["orders"]]
    return _book["orders"]


def orders_total():
    return len(orders_get())


def _history(rows, field, start, end):
    """MT5 receives UTC datetime bounds; the bridge applies the finer millisecond cut."""
    first, last = round(start.timestamp() * 1000), round(end.timestamp() * 1000)
    result = [row for row in rows if first <= row[field] <= last]
    if _scenario in ("vanish-cancel", "vanish-expire"):
        with (_root / "polls.jsonl").open("a", encoding="ascii") as log:
            print(json.dumps([field, first, last, [r["ticket"] for r in result]]), file=log)
    return result


def history_orders_get(start, end):
    rows = _history(_book["history"], "time_done_msc", start, end)
    if _scenario == "foreign-order":
        return [dict(row, symbol="GBPUSD") for row in rows]
    if _scenario == "wrong-policy":
        return [dict(row, type_filling=2) for row in rows]
    if _scenario == "late-signal" and not (_root / "history.ready").exists():
        return []
    return [] if _scenario == "late" else rows


def history_deals_get(start, end):
    global _deal_reads
    _deal_reads += 1
    rows = _history(_book["deals"], "time_msc", start, end)
    if _scenario == "late-zero":
        # Inject a single historical execution at the chosen account read.
        event = json.loads((_root / "late.json").read_text())
        if _deal_reads == event["read"]:
            rows.extend(_history([event["deal"]], "time_msc", start, end))
    if _scenario in ("late-zero", "retry-marker"):
        with (_root / "reads.jsonl").open("a", encoding="ascii") as log:
            print(json.dumps([row["ticket"] for row in rows]), file=log)
    if _scenario == "catch-up" and rows and not _book["history"]:
        # A sees the deal first. The next read in this process sees the rest.
        _book["positions"], _book["history"] = complete_fill
        _save()
    if _scenario in ("vanish-cancel", "vanish-expire") and any(
            row["order"] == pending["ticket"] for row in rows):
        # A ends with the new deal. Preserve all earlier trades in image B.
        deal = _book["deals"].pop()
        _book["history"].append(dict(pending, state=2 if _scenario == "vanish-cancel" else 6,
                                      time_done_msc=deal["time_msc"]))
        _save()
    if _scenario == "entry-missing":
        return [{key: value for key, value in row.items() if key != "entry"}
                for row in rows]
    if _scenario == "late-signal" and not (_root / "history.ready").exists():
        return []
    if _scenario == "late-close":
        return [row for row in rows if row["entry"] == 0]
    if _scenario == "inout":
        return [dict(row, entry=2) for row in rows]
    if _scenario == "extra" and rows:
        return rows + [dict(rows[0], ticket=999, order=888)]
    if _scenario == "first":
        return rows[:1]
    if _scenario == "reverse":
        return list(reversed(rows))
    return [] if _scenario == "late" else rows


def _event_msc():
    """Only executions and order events use the scenario clock, never quotes."""
    stamp = os.environ.get("MT5BRIDGE_FAKE_EVENT_MSC")
    return int(stamp) if stamp else time.time_ns() // 1_000_000


def _fill(request, order, deal):
    now = _event_msc()
    symbol, side, volume = request["symbol"], request["type"], request["volume"]
    identity = order
    closing = "position" in request
    if closing:
        position, = positions_get()
        if (position["ticket"] != request["position"] or position["type"] == side or
                position["symbol"] != symbol or position["volume"] < volume):
            raise RuntimeError("unqualified position close")
        identity = position["identifier"]
        remaining = Decimal(str(position["volume"])) - Decimal(str(volume))
        _book["positions"] = [dict(position, volume=float(remaining))] if remaining else []
    else:
        _book["positions"].append(_position(identity, side, volume, now, symbol))
    _book["history"].append(dict(
        ticket=order, position_id=identity, position_by_id=0, magic=0, type=side,
        state=4, reason=0, type_time=0, type_filling=request["type_filling"],
        volume_initial=volume, volume_current=0.0, price_open=1.2, price_current=1.2,
        price_stoplimit=0.0, sl=0.0, tp=0.0, time_setup_msc=now, time_done_msc=now,
        time_expiration_msc=0, symbol=symbol, comment=""))
    _book["deals"].append(dict(
        ticket=deal, order=order, position_id=identity, type=side, symbol=symbol,
        magic=0, entry=int(closing), reason=0, volume=volume, price=1.2, profit=0.0,
        commission=0.0, swap=0.0, fee=0.0, time_msc=now, comment=""))


def _late_fill(amount):
    """Execute a distinct deal of the same active order without another request."""
    row, = _book["orders"]
    position, = _book["positions"]
    parent = _book["deals"][-1]
    assert parent["order"] == row["ticket"]
    now = _event_msc()
    amount = Decimal(str(amount))
    rest = Decimal(str(row["volume_current"])) - amount
    assert rest >= 0
    row["volume_current"] = float(rest)
    if not rest:
        _book["orders"].clear()
        _book["history"].append(dict(row, state=4, time_done_msc=now))
    volume = Decimal(str(position["volume"])) + (-amount if parent["entry"] else amount)
    _book["positions"] = [dict(position, volume=float(volume), time_update_msc=now)] if volume else []
    _book["deals"].append(dict(parent, ticket=parent["ticket"] + 1,
                               time_msc=now, volume=float(amount)))
    _save()


def _first_execution():
    """Deliver the last submitted OPEN's fill, keeping all previous order/deal history."""
    global pending, complete_fill
    pending, = _book["orders"]
    _book["orders"].clear()
    _fill(_book["requests"][-1], pending["ticket"], pending["ticket"] + 1)
    _book["history"][-1]["time_setup_msc"] = pending["time_setup_msc"]
    if _scenario in ("vanish-cancel", "vanish-expire"):
        (_root / "complete.json").write_text(json.dumps(_book), encoding="utf-8")
    if _scenario != "first-execution":
        complete_fill = _book["positions"], _book["history"]
        _book["positions"], _book["history"] = [], _book["history"][:-1]
    _save()


if _scenario in ("first-execution", "catch-up", "vanish-cancel", "vanish-expire") and _book["orders"]:
    _first_execution()


if _scenario == "late-return" and _book["orders"]:
    _late_fill(0.01)


def order_send(request):
    """Count even malformed requests and failures; no retry is invisible to the audit."""
    if os.environ.get("MT5BRIDGE_TRACE_EXECUTION"):
        os.write(2, b"fake order_send entered\n")
    _book["requests"].append(dict(request))
    _save()
    if os.environ.get("MT5BRIDGE_TRACE_EXECUTION"):
        os.write(2, b"fake request saved\n")
    with (_root / "calls.txt").open("a", encoding="ascii") as stream:
        stream.write(f"{len(_book['requests'])}\n")
        stream.flush()
        os.fsync(stream.fileno())
    if _scenario == "entered":
        os._exit(73)
    if _scenario == "slow":
        time.sleep(0.5)
    if _scenario == "reinitialize":
        deadline = time.monotonic() + 3
        while not (_root / "initialized").exists():
            if time.monotonic() > deadline:
                (_root / "init-timeout").touch()
                break
            time.sleep(0.01)
    if _scenario == "stop-race":
        time.sleep(0.5)
        (_root / "transport-returning").touch()
    if _scenario == "exception":
        raise RuntimeError("transport unavailable")
    if _scenario == "none":
        return None
    if _scenario == "malformed":
        return {"retcode": 10009}
    if request["action"] == 8:
        row, = _book["orders"]
        if _scenario == "uncertain-remove":
            return None
        if request != {"action": 8, "order": row["ticket"]} or row["type_filling"] != 2:
            raise RuntimeError("unqualified cancellation")
        if _scenario == "racing-fill":
            _late_fill(0.01)
        refused = _scenario in ("reject", "refused-remove")
        if not refused and _scenario != "remove-pending":
            _book["orders"].clear()
            _book["history"].append(dict(row, state=2, time_done_msc=_event_msc()))
            _save()
        if _scenario == "lost-remove":
            os._exit(73)
        return dict(retcode=10006 if refused else 10009,
                    order=row["ticket"], deal=0, retcode_external=0, request_id=71,
                    volume=0.0, price=0.0, bid=0.0, ask=0.0, comment="fake", request=request)
    order = 7000 + 10 * len(_book["requests"])
    deal = order + 1
    if _scenario == "closed-short":
        return {"retcode": 10018}
    retcode = {"reject": 10006, "requote": 10004, "closed": 10018,
               "closed-with-deal": 10018}.get(_scenario, 10009)
    if retcode == 10009:
        returning = _scenario in ("return-partial", "refused-remove", "uncertain-remove",
                                  "blocked-remove", "placed-partial")
        fill = dict(request, volume=0.01) if returning or _scenario == "ioc-close" else request
        _fill(fill, order, deal)
        if _scenario in ("split", "first"):
            first = _book["deals"][-1]
            first["volume"] = 0.01
            _book["deals"].append(dict(first, ticket=deal + 1, volume=0.02))
        elif returning:
            retcode = 10010
            row = _book["history"].pop()
            row.update(state=3, volume_initial=request["volume"], time_done_msc=0,
                       volume_current=float(Decimal(str(request["volume"])) - Decimal("0.01")))
            _book["orders"].append(row)
        elif _scenario == "ioc-close":
            retcode = 10010
            _book["history"][-1].update(state=2, volume_initial=request["volume"],
                                         volume_current=0.02)
        elif _scenario == "ioc":
            retcode = 10010
            _book["history"][-1].update(state=2, volume_current=0.02)
            _book["deals"][-1]["volume"] = 0.01
            _book["positions"][-1]["volume"] = 0.01
        elif _scenario == "invalid-deal":
            _book["deals"][-1]["volume"] = 0.015
        elif _scenario == "overfill":
            _book["deals"][-1]["volume"] = 0.04
        _save()
        if _scenario == "lost-close":
            os._exit(73)
    else:
        order = 0
        deal = deal if _scenario == "closed-with-deal" else 0
    if _scenario.startswith("placed"):
        retcode, deal = 10008, 0
        if _scenario in ("placed", "placed-reused"):
            row = _book["history"].pop()
            _book["positions"].clear()
            _book["deals"].pop()
            if _scenario == "placed-reused":
                # The only matching history belongs to an earlier cancelled order.
                order = _book["history"][0]["ticket"]
            else:
                _book["orders"].append(dict(row, state=1, position_id=0, time_done_msc=0,
                                            volume_current=request["volume"]))
        elif _scenario == "placed-timeout":
            retcode = 10012
        elif _scenario == "placed-echo":
            request = dict(request, symbol="GBPUSD")
        elif _scenario == "placed-split":
            first = _book["deals"][-1]
            first["volume"] = 0.01
            _book["deals"].insert(0, dict(first, ticket=order + 2, volume=0.02))
        elif _scenario == "placed-done":
            retcode = 10009
        _save()
    if _scenario == "wrong-echo":
        request = dict(request, price=1.111)
    if _scenario == "bool-ticket":
        order = True
    if _scenario == "rejection-with-fill":
        retcode = 10006
    if _scenario == "foreign-echo":
        request = dict(request, position=98765)
    if _scenario == "named":
        echo = dict(action=0, magic=0, order=0, symbol="", volume=0.0, price=0.0,
                    stoplimit=0.0, sl=0.0, tp=0.0, deviation=0, type=0, type_filling=0,
                    type_time=0, expiration=0, comment="", position=0, position_by=0)
        echo.update(request)
        request = namedtuple("TradeRequest", echo)(**echo)
    result = dict(retcode=retcode, order=order, deal=deal,
                  retcode_external=int(_scenario == "placed-external"),
                  request_id=71, volume=_book["requests"][-1]["volume"], price=1.2, bid=1.19,
                  ask=1.2, comment="fake", request=request)
    if _scenario == "placed-volume":
        result["volume"] = 0.015
    elif _scenario == "placed-overfill":
        result["volume"] = 0.04
    elif _scenario == "placed":
        result["volume"] = 0.0
    return namedtuple("OrderSendResult", result)(**result) if _scenario == "named" else result
