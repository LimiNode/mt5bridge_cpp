"""Inspect a DEMO preflight, or explicitly run one bounded 0.01-lot V1 session.

No raw requests. The only possible calls with broker effects are a typed OPEN
and one reduction of that exact, proved trade in the same process.
"""

import argparse
import ctypes as ct
from decimal import Decimal
from functools import cache
import importlib.util
import math
import os
from pathlib import Path
import sys
import time


# Public V1 values (include/mt5bridge/trade/manager.h), not MetaTrader enums.
OPEN, CLOSE, BUY, MARKET, FOK, IOC = 1, 2, 1, 1, 1, 2
IDLE, RECONCILING, PARTIAL, FILLED, CLOSED = 1, 7, 8, 9, 11
CONFIRMED = 1
QUANTITY = 10_000_000  # 0.01 lots, never a caller-selected amount
TRADE = 1


@cache
def market_helpers():
    """Load only the adjacent helper, even when -I omits the script directory."""
    path = Path(__file__).resolve().with_name("demo_market.py")
    loaded = sys.modules.get("demo_market")
    if getattr(loaded, "__file__", None) and Path(loaded.__file__).resolve() == path:
        return loaded
    spec = importlib.util.spec_from_file_location("demo_market", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def require(condition, reason):
    if not condition:
        raise RuntimeError(reason)


def field(record, key):
    """Read the real namedtuple or a test dictionary, without defaulting missing fields."""
    return record[key] if isinstance(record, dict) else getattr(record, key)


def policy(args, account, terminal, symbol):
    """The supervised exercise is deliberately narrower than Manager V1."""
    require(account and terminal and symbol, "account, terminal or symbol unavailable")
    require(field(account, "server") == args.server and field(account, "login") == args.login,
            "actual account does not match the explicit server/login")
    mode = field(account, "trade_mode")
    require(type(mode) is int and mode == 0, "not a DEMO account")
    require(field(terminal, "connected") is True and field(terminal, "trade_allowed") is True
            and field(terminal, "tradeapi_disabled") is False
            and field(account, "trade_allowed") is True and field(account, "trade_expert") is True,
            "terminal or account permission unavailable")
    require(field(symbol, "name") == args.symbol, "symbol mismatch")
    minimum, maximum, step = (Decimal(str(field(symbol, key))) for key in
                              ("volume_min", "volume_max", "volume_step"))
    amount = Decimal("0.01")
    execution, mask = field(symbol, "trade_exemode"), field(symbol, "filling_mode")
    require(all(v.is_finite() and v > 0 for v in (minimum, maximum, step))
            and minimum == amount <= maximum and amount % step == 0,
            "require an actual minimum of 0.01 lots and a compatible grid")
    require(execution == 2 and field(symbol, "trade_mode") == 4 and field(symbol, "order_mode") & 1
            and mask & 3, "smoke requires full Market Execution and FOK or IOC")
    return FOK if mask & 1 else IOC


def check_quote(quote, now_ms):
    require(quote is not None, "current quote unavailable")
    stamp = field(quote, "time_msc")
    bid, ask = field(quote, "bid"), field(quote, "ask")
    require(type(stamp) is int and stamp > 0 and 0 <= now_ms - stamp <= 2_000
            and all(type(p) in (float, int) and math.isfinite(p) for p in (bid, ask))
            and 0 < bid <= ask, "unknown time, stale, future or invalid price")


def preflight(mt5, args):
    """Read-only diagnostic before any worker exists; not a submit permit."""
    started = time.monotonic()
    symbol = mt5.symbol_info(args.symbol)
    filling = policy(args, mt5.account_info(), mt5.terminal_info(), symbol)
    quote = mt5.symbol_info_tick(args.symbol)
    require(quote is not None, "current quote unavailable")
    status = mt5.last_error()
    require(isinstance(status, tuple) and len(status) == 2 and type(status[0]) is int
            and status[0] == 1, "unconfirmed terminal head")
    check_quote(quote, market_helpers().utc_ms())
    print(f"DEMO {args.server} login={args.login} symbol={args.symbol} "
          f"execution={field(symbol, 'trade_exemode')} filling_mask={field(symbol, 'filling_mode')} "
          f"min={field(symbol, 'volume_min')} max={field(symbol, 'volume_max')} "
          f"step={field(symbol, 'volume_step')} preflight_ms={(time.monotonic() - started) * 1000:.1f}",
          flush=True)
    return filling


def run_session(bridge, args, filling):
    api = bridge.manager_api_v1()
    require(api is not None, "TradeManager V1 not available")
    handle = ct.c_uint64()
    options = bridge.Mt5ManagerOptionsV1(ct.sizeof(bridge.Mt5ManagerOptionsV1), 8, args.login,
                                        args.server.encode(), str(args.journal).encode())

    def snapshot():
        state = bridge.Mt5ManagerSnapshotV1()
        bridge._check_error(api.snapshot(handle, ct.byref(state)))
        return state

    def trace(state):
        print(f"trade={state.trade_id} operation={state.operation_id} status={state.status} "
              f"retcode={state.retcode} barrier={state.barrier_reached} "
              f"executed={state.executed_nanolots} open={state.open_nanolots} "
              f"position={state.position_identifier} ticket={state.position_ticket} "
              f"reconciliation={state.needs_reconciliation}", flush=True)

    def wait(command):
        deadline = time.monotonic() + args.wait
        revision = 0
        while time.monotonic() < deadline:
            state = snapshot()
            if state.revision != revision:
                trace(state)
                revision = state.revision
            if state.command_id == command and state.command_complete:
                if state.status not in (RECONCILING, PARTIAL) or not state.needs_reconciliation:
                    return state
            time.sleep(0.1)
        raise RuntimeError("observation timeout: keep this journal, use --observe; do not resend")

    def deal(action, operation, opened=None):
        request = bridge.Mt5ManagerIntentV1(ct.sizeof(bridge.Mt5ManagerIntentV1),
            action, TRADE, operation, QUANTITY, args.symbol.encode() if action == OPEN else None,
            BUY if action == OPEN else 0, filling, MARKET, 0, 0, 0)
        command = ct.c_uint64()
        since = market.wait_new(args.wait)
        positions = bridge.positions()
        require(not bridge.orders(), "active order present")
        if opened is None:
            require(not positions, "account is not flat")
        else:
            require(len(positions) == 1 and positions[0].identifier == opened.position_identifier
                    and positions[0].ticket == opened.position_ticket,
                    "expected only the proved position")
        require(policy(args, *market.capabilities()) == filling, "execution policy changed")
        tick = market.sample()
        require(not market.conflicting_prices, "conflicting prices at the latest timestamp")
        check_quote(tick, demo_market.utc_ms())
        require(tick.time_msc > since, "quote predates this command")
        submitted = api.submit(handle, ct.byref(request), ct.byref(command))
        print(f"submitted V1 action={action} result={submitted}", flush=True)
        bridge._check_error(submitted)
        result = wait(command.value)
        require(result.command_trade_id == result.trade_id == TRADE
                and result.command_operation_id == result.operation_id == operation
                and result.action == action and result.command_action == action
                and result.barrier_reached and result.certainty == CONFIRMED
                and not result.needs_reconciliation and not result.pending_nanolots
                and result.requested_nanolots == result.executed_nanolots == QUANTITY,
                "no proven execution; do not issue another order")
        return result

    bridge._check_error(api.start(ct.byref(options), ct.byref(handle)))
    try:
        if args.observe:
            wait(0)
            return
        initial = snapshot()
        require(initial.status == IDLE and not initial.trade_id and not initial.needs_reconciliation,
                "journal not empty; use --observe, never substitute a new journal")
        demo_market = market_helpers()
        with demo_market.DemoMarket(bridge, args.symbol) as market:
            opened = deal(OPEN, 1)
            require(opened.status == FILLED and opened.open_nanolots == QUANTITY
                    and opened.position_identifier and opened.position_ticket and opened.order_ticket
                    and opened.deal_ticket, "no isolated opening; no automatic reduction")
            closed = deal(CLOSE, 2, opened)
        require(closed.status == CLOSED and not closed.open_nanolots
                and closed.position_identifier == opened.position_identifier,
                "exit not proved; preserve the journal")
        print("confirmed one DEMO round trip")
    finally:
        bridge._check_error(api.stop(handle))


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--dll", required=True, type=Path)
    parser.add_argument("--server", required=True)
    parser.add_argument("--login", required=True, type=int)
    parser.add_argument("--symbol", required=True)
    parser.add_argument("--journal", type=Path)
    parser.add_argument("--wait", type=int, default=60, help="observation deadline, seconds (1..120)")
    action = parser.add_mutually_exclusive_group()
    action.add_argument("--observe", action="store_true", help="recover, never send")
    action.add_argument("--confirm-one-demo-round-trip", action="store_true",
                        help="one 0.01-lot BUY and one proved CLOSE, empty session only")
    args = parser.parse_args()
    require(sys.version_info[:2] == (3, 11) and ct.sizeof(ct.c_void_p) == 8,
            "use the matching x64 CPython 3.11")
    require(args.dll.is_absolute() and args.dll.is_file(), "explicit absolute DLL required")
    require(0 < args.login < 2**64 and args.server and args.symbol and 1 <= args.wait <= 120,
            "invalid identity, symbol or timeout")
    if args.observe or args.confirm_one_demo_round_trip:
        require(args.journal and args.journal.is_absolute() and args.journal.is_dir(),
                "specify the existing shared absolute journal directory")

    os.environ["MT5BRIDGE_DLL"] = str(args.dll)
    sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "python"))
    import mt5bridge_py as bridge
    import MetaTrader5 as mt5

    if "MT5BRIDGE_FAKE_SESSION" in os.environ:
        require(getattr(mt5, "FAKE_SESSION_ONLY", False) is True, "fake module not loaded")
    bridge.init(sys.base_prefix)
    try:
        if args.observe:
            # Recovery must still be possible outside the trading session.
            run_session(bridge, args, None)
        else:
            filling = preflight(mt5, args)
            if args.confirm_one_demo_round_trip:
                run_session(bridge, args, filling)
            else:
                print("read only; no command submitted")
    finally:
        bridge.shutdown()


if __name__ == "__main__":
    try:
        main()
    except Exception as error:
        print(f"stopped: {error}", file=sys.stderr)
        sys.exit(1)
