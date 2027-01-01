"""Exercise the actual smoke session under -I with the file-backed broker and a paced tape."""

import os
from pathlib import Path
import runpy
import sys
import time
from types import SimpleNamespace


def run():
    """Never start a runtime unless the exact fixture and private working directory match."""
    root = Path(__file__).resolve().parent
    fake = root / "fake_manager_mt5_module"
    if (not sys.flags.isolated or Path.cwd() != Path(os.environ["MT5BRIDGE_FAKE_SESSION"])
            or os.environ["MT5BRIDGE_FAKE_DEMO"] != "1"):
        raise RuntimeError("isolated fake session required")
    sys.path.insert(0, str(fake))
    import MetaTrader5 as mt5
    if Path(mt5.__file__).resolve() != fake / "MetaTrader5.py" or not mt5.FAKE_SESSION_ONLY:
        raise RuntimeError("wrong broker module")

    script = root.parent / "examples" / "managed_demo_smoke.py"
    sys.argv[0] = str(script)
    if os.environ["MT5BRIDGE_FAKE_SCENARIO"] != "gate" or "--observe" in sys.argv:
        runpy.run_path(str(script), run_name="__main__")
        return

    sys.path.insert(0, str(root.parent / "python"))
    import mt5bridge_py as bridge
    smoke = runpy.run_path(str(script))
    market = smoke["market_helpers"]()
    fault = os.environ["MT5BRIDGE_GATE_FAULT"]
    target = int(os.environ["MT5BRIDGE_GATE_DEAL"])
    original_info, original_read = mt5.symbol_info_tick, mt5.copy_ticks_from
    original_positions = bridge.positions
    original_api = bridge.manager_api_v1
    active = None
    phase = ""
    tie = None
    reads = 0
    visits = {}
    submits = 0

    def counted_api():
        table = original_api()

        def submit(*args):
            nonlocal submits
            submits += 1
            print("enter submit", submits, flush=True)
            return table.submit(*args)

        return SimpleNamespace(start=table.start, snapshot=table.snapshot, stop=table.stop, submit=submit)

    def info(symbol):
        row = original_info(symbol)
        if phase == "clock":
            row["time_msc"] += 7_200_000
        elif phase == "between":
            row["ask"] += .001
        return row

    def read(symbol, when, count, flags):
        nonlocal reads, phase
        if phase in ("delay", "reset"):
            mt5._status = (4403 if phase == "delay" else -10004, "interrupted")
            if phase == "reset":
                phase = ""
            return None
        rows = original_read(symbol, when, count, flags)
        lower = round(when.timestamp() * 1000)
        # Hold A,A until the overlap can no longer detect a loss on T.
        if phase == "expire-tail" and lower > mt5._tape[-1]:
            phase = "shrink"
        if len(rows):
            stamp = int(rows["time_msc"][-1])
            visits[stamp] = visits.get(stamp, 0) + 1
        if phase == "shrink" and len(rows) and rows["time_msc"][-1] == mt5._tape[-1]:
            if lower == mt5._tape[-1]:
                reads += 1
            return rows[:-1].copy()
        if tie is not None:
            tied = (rows["time_msc"] == tie).nonzero()[0]
            if len(tied) == 2:
                if fault == "volume":
                    rows["volume"][tied[0]] = 1
                elif fault == "between":
                    rows["ask"][tied[1]] += .001
                else:
                    rows["bid"][tied[0]] -= .01
        return rows

    def advance(copies=1):
        previous = market.utc_ms()
        time.sleep(.002)
        stamp = market.utc_ms()
        if stamp <= previous:
            raise AssertionError("fixture clock did not advance")
        mt5._tape.extend([stamp] * copies)
        return stamp

    class Paced(market.DemoMarket):
        """Keep all actual decisions; release a tick after wait_new starts."""
        def wait_new(self, seconds):
            nonlocal active
            active = self
            self.armed = True
            return super().wait_new(seconds)

        def sample(self):
            value = super().sample()
            if self.armed:
                self.armed = False
                advance(2 if fault == "shrink" else 1)
            return value

    def wait(label, predicate):
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            d = active._diagnostics()
            if predicate(d):
                print("observed", label, d.status, d.error, d.lag_ms, d.rewrites, d.reconnects,
                      "short", reads, flush=True)
                return
            time.sleep(.005)
        raise AssertionError(("source did not reach", label, phase, reads))

    def positions():
        """Stall only the example's inventory check, with no pump or native lane held."""
        nonlocal phase, tie
        value = original_positions()
        if submits + 1 != target:
            return value
        print("inventory", target, fault, "positions", len(value), flush=True)
        if fault == "shrink":
            phase = "expire-tail"
            wait(fault, lambda d: reads >= 3)
            phase = ""
            new = advance()
            wait("restored", lambda d: visits.get(new, 0) >= 3 and d.status == 1)
        elif fault in ("within", "between", "volume", "later"):
            if fault == "between":
                tie = mt5._tape[-1]
                phase = fault
                mt5._tape.append(tie)
            else:
                tie = advance(2)
            wait(fault, lambda d: d.lag_ms == -3 and d.status == 1 and not d.rewrites)
            if fault == "later":
                new = advance()
                wait("unambiguous", lambda d: visits.get(new, 0) >= 3 and d.status == 1)
        elif fault == "reset":
            phase = fault
            wait(fault, lambda d: d.reconnects == 1)
        else:
            phase = fault.split("-")[0]
            wait(fault, lambda d: d.lag_ms == -2 if phase == "clock" else
                 d.status == 2 and d.error == 4403)
            if fault.endswith("-recover"):
                phase = ""
                wait("healthy", lambda d: d.status == 1 and 0 <= d.lag_ms <= 2000 and
                     not (d.error or d.reconnects or d.rewrites))
        return value

    bridge.manager_api_v1, bridge.positions = counted_api, positions
    mt5.symbol_info_tick, mt5.copy_ticks_from = info, read
    market.DemoMarket = Paced
    smoke["main"]()


if __name__ == "__main__":
    try:
        run()
    except RuntimeError as error:
        print("stopped:", error, file=sys.stderr)
        sys.exit(1)
