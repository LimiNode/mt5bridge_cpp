"""Crash/restart qualification using ordinary commands in separate Windows processes."""

from contextlib import contextmanager
import json
import os
from pathlib import Path
import platform
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time


EXE, HOME_PATH = sys.argv[1:3]
FAKE_MODULE = Path(__file__).resolve().parent / "fake_manager_mt5_module"
T0 = 1_700_000_000_000
DAY = 86_400_000


def check(ok, *info):
    if not ok:
        raise AssertionError(info)


@contextmanager
def execution_case(case=""):
    """Keep the original journal, broker files and per-child traces on the first failure."""
    # Session records bind the absolute path. A copy at a different path cannot be replayed.
    root = tempfile.mkdtemp(prefix="execution-failure-", dir=Path.cwd())
    trace = Path(root, "dispatch.log")
    suite = sys.argv[3:] or ["session"]
    trace.write_text(f"seed=deterministic suite={suite} case={case} journal={Path(root, 'journal')} "
                     f"python={sys.version} system={platform.platform()} executable={EXE}\n",
                     encoding="utf-8")
    try:
        yield root
    except Exception:
        print("failed execution preserved:", root, file=sys.stderr, flush=True)
        print(trace.read_text(encoding="utf-8"), file=sys.stderr, flush=True)
        raise
    shutil.rmtree(root)


def child(root, action="open", scenario="ok", revision=0, mutation="", crash=False,
          mode=2, filling=1, deviation="-", trade_mode=4, at=None):
    env = dict(os.environ, PYTHONHOME=HOME_PATH, PYTHONPATH=str(FAKE_MODULE),
               MT5BRIDGE_FAKE_SESSION=root, MT5BRIDGE_FAKE_SCENARIO=scenario,
               MT5BRIDGE_FAKE_TRADE_MODE=str(trade_mode),
               MT5BRIDGE_MUTATION=mutation, MT5BRIDGE_FAKE_MODE=str(mode), PYTHONDONTWRITEBYTECODE="1")
    env["PATH"] = os.pathsep.join((HOME_PATH, env["PATH"]))
    env["MT5BRIDGE_FAKE_EVENT_MSC"] = "" if at is None else str(at)
    command = [EXE, root, action, str(revision), mutation, str(mode), str(filling), str(deviation)]
    if at is not None:
        command.append(str(at))
    trace = Path(root, "dispatch.log")
    if trace.exists():
        env["MT5BRIDGE_TRACE_EXECUTION"] = "1"
        with trace.open("a", encoding="utf-8") as log:
            print(action, scenario, revision, mutation, mode, filling, deviation, at, file=log)
    started = time.monotonic_ns()
    try:
        result = subprocess.run(command, env=env,
                                timeout=12, capture_output=True, text=True, errors="replace")
    except subprocess.TimeoutExpired as error:
        if trace.exists():
            with trace.open("a", encoding="utf-8") as log:
                print("timeout", error.stdout, error.stderr, file=log)
        raise
    if trace.exists():
        with trace.open("a", encoding="utf-8") as log:
            print("exit", result.returncode, "duration_ns", time.monotonic_ns() - started,
                  "\nstdout:", result.stdout, "stderr:", result.stderr, file=log)
    check(result.returncode == (73 if crash else 0), action, scenario, revision,
          result.returncode, result.stdout, result.stderr)
    print(action, scenario, revision, mutation, result.stdout.strip(), flush=True)
    if crash:
        return None
    rows = result.stdout.splitlines()
    check(len(rows) == (1 if action in ("recover-only", "refresh-only") else 2), rows, result.stderr)
    return [row.split() for row in rows]


def audit(root, calls):
    book = Path(root, "broker.json")
    log = Path(root, "calls.txt")
    requests = json.loads(book.read_text(encoding="utf-8"))["requests"] if book.exists() else []
    check(len(requests) == calls, requests, calls)
    check((len(log.read_text().splitlines()) if log.exists() else 0) == calls, calls)
    return requests


def market():
    with execution_case() as root:
        first, final = child(root)
        check(first[0] == "reconciling" and final[0:6] == ["filled", "7", "1", "1", "1", "1"],
              first, final)
        check(audit(root, 1) == [dict(action=1, type=0, type_filling=1,
                                     symbol="EURUSD", volume=1.0)])
        check(child(root, "recover")[-1][0] == "filled")
        check(child(root)[0][0] == "filled")
        audit(root, 1)
    for mutation in ("lease", "account", "real", "contest", "denied", "filling", "step", "exposure"):
        with execution_case() as root:
            check(child(root, mutation=mutation)[0][0] == "blocked", mutation)
            check(child(root, "recover")[0][0] == "blocked")
            audit(root, 0)
    for scenario in ("reject", "none", "exception", "malformed", "late"):
        with execution_case() as root:
            first, final = child(root, scenario=scenario)
            check(final[0] == ("rejected" if scenario == "reject" else "reconciling"), final)
            if scenario == "reject":
                check(first[-2] == "10006")
            else:
                expected = "filled" if scenario == "late" else "reconciling"
                check(child(root, "recover")[-1][0] == expected)
            retry, observed = child(root)
            check(retry[0] == observed[0] and retry[0] != "idle", retry, observed)
            audit(root, 1)


def interruptions():
    with execution_case() as root:
        child(root, "before", crash=True)
        check(child(root, "recover")[-1][0] == "idle")
        audit(root, 0)
    with execution_case() as root:
        child(root, scenario="entered", crash=True)
        for action in ("recover", "open"):
            check(child(root, action)[-1][0] == "reconciling")
            audit(root, 1)
    # 1..6: create through rebase. 7..8: barrier/submitting. 9..12: result and settlement.
    for revision in range(1, 13):
        with execution_case() as root:
            child(root, revision=revision, crash=True)
            expected = "blocked" if revision <= 6 else "reconciling" if revision <= 8 else "filled"
            for action in ("recover", "open"):
                row = child(root, action)[-1]
                check(row[0] == expected, revision, row)
                check(int(row[-1]) == int(revision >= 7), row)
                audit(root, int(revision >= 9))


def quantities():
    for value in (1, 3, 5, 10, 25, 50):
        with execution_case() as root:
            units = str(value * 10_000_000)
            cmd = "nano:" + units
            scenario = "quarter" if value >= 25 else "ok"
            row = child(root, cmd, scenario)[-1]
            check(row[0] == "filled" and row[3:7] == [units, units, units, "0"], row)
            check(audit(root, 1)[0]["volume"] == value / 100)
            check(child(root, "recover", "step")[-1][3:7] == row[3:7])
    for units, scenario in ((0, "ok"), (15_000_000, "ok"), (10_000_000, "quarter"),
                            (2**64 - 1, "ok"), (101_000_000_000, "ok")):
        with execution_case() as root:
            check(child(root, f"nano:{units}", scenario)[0][0] == "invalid")
            audit(root, 0)
    for scenario in ("split", "first", "ioc", "invalid-deal", "overfill"):
        with execution_case() as root:
            initial = child(root, "nano:30000000", scenario)[-1]
            if scenario in ("invalid-deal", "overfill"):
                check(initial[0] == "reconciling" and initial[5] == "0", initial)
                continue
            if scenario == "ioc":
                check(initial[0] == "partial" and initial[3:7] ==
                      ["30000000", "10000000", "10000000", "0"], initial)
                check(child(root, "terminal-order")[-1][3:7] == initial[3:7])
            else:
                if scenario == "first":
                    check(initial[0] == "partial" and initial[4:7] ==
                          ["10000000", "10000000", "20000000"], initial)
                else:
                    check(initial[0] == "filled", initial)
                for mode in ("reverse", "ok"):
                    final = child(root, "recover", mode)[-1]
                    check(final[0] == "filled" and final[4:7] ==
                          ["30000000", "30000000", "0"], final)
            audit(root, 1)


def pending_image(path, original, terminal=False):
    """Only the allowed lifecycle, CAS revision and observation suffix may advance."""
    data = path.read_bytes()
    offset = 28
    for _ in range(3):  # server, immutable request and original receipt
        offset += 4 + struct.unpack_from("<I", original, offset)[0]
    offset += 3 * 8  # login, trade and operation
    check(data[28:offset] == original[28:offset])
    # Includes result_source_revision, barrier token, zero settlement, descriptor,
    # order binding and the complete v11 waiting observation.
    check(data[offset + 16:len(original)] == original[offset + 16:])
    if data == original:
        return False, []
    op, journal, revision = struct.unpack_from("<IIQ", data, offset)
    expected = struct.unpack_from("<II", original, offset) if terminal else (4, 5)
    check((op, journal) == expected and revision > struct.unpack_from("<Q", original, offset + 8)[0])
    version, = struct.unpack_from("<I", data, 8)
    if version == 11:
        check(len(data) == len(original))
        return False, []
    reading, count = struct.unpack_from("<II", data, len(original))
    witnesses = list(struct.iter_unpack("<QQQq", data[len(original) + 8:]))
    check(version == (13 if terminal else 12) and reading in (0, 1) and len(witnesses) == count)
    return bool(reading), witnesses


def disappearing_deal():
    """Order and position reads race the first deal, which is absent on the next poll."""
    with execution_case() as root:
        waiting = child(root, "nano:30000000", "placed", at=T0)[-1]
        first, second = child(root, "two-polls", "catch-up", at=T0 + 1)
        check(first == waiting and second[0] == "filled" and second[4:7] == ["30000000", "30000000", "0"])
        check(child(root, "recover", at=T0 + 1)[-1] == second)
        audit(root, 1)
    for scenario in ("vanish-cancel", "vanish-expire"):
        for restart in (False, True):
            with execution_case() as root:
                options = dict(at=T0 + 4, filling=0)
                waiting = child(root, "nano:30000000", "placed", at=T0, filling=0)[-1]
                path, = Path(root, "journal").glob("op-*.bin")
                pending = path.read_bytes()
                if restart:
                    first = child(root, "recover", scenario, **options)[-1]
                    second = child(root, "recover", **options)[-1]
                else:
                    first, second = child(root, "two-polls", scenario, **options)
                check(first == second == waiting and waiting[0] == "reconciling",
                      scenario, restart, first, second)
                expected = (False, [(7011, 7010, 30000000, T0 + 4)])
                check(pending_image(path, pending) == expected)
                for action in ("nano:30000000", "close:2:10000000", "cancel:2", "next:10000000"):
                    row = child(root, action, **options)[0]
                    check(row[0] == ("reconciling" if action.startswith("nano:") else "blocked"),
                          action, row)
                check(pending_image(path, pending) == expected)
                check(not list(Path(root, "journal").glob("opening_*/*/*.bin")))
                audit(root, 1)


def cumulative_observations():
    """Reordered repeats, a lost second deal and a replacement with an identical sum."""
    with execution_case() as root:
        action = "nano:30000000"
        child(root, action, "placed-split", revision=10, crash=True, at=T0)
        path, = Path(root, "journal").glob("op-*.bin")
        original = path.read_bytes()
        book = Path(root, "broker.json")
        complete = json.loads(book.read_text())
        second, first = complete["deals"]
        first_seen = (7011, 7010, 10000000, T0)
        both = [first_seen, (7012, 7010, 20000000, T0)]

        def unresolved(data, seen, cmd="recover"):
            book.write_text(json.dumps(data))
            result = child(root, cmd, at=T0 + 1)[-1]
            check(result[0] == "reconciling" and result[4:7] == ["0", "0", "30000000"], result)
            check(pending_image(path, original) == (False, seen))
            check(not list(Path(root, "journal").glob("opening_*/*/*.bin")))
            audit(root, 1)

        partial = dict(complete, positions=[], history=[], deals=[first])
        unresolved(partial, [first_seen])
        unresolved(partial, [first_seen], "forge-proof")
        cancelled = dict(complete["history"][0], state=2, volume_current=0.03, position_id=0)
        unresolved(dict(partial, history=[cancelled], deals=[]), [first_seen])
        unresolved(dict(partial, deals=[second]), both)
        unresolved(dict(partial, deals=[first, second]), both)
        unresolved(dict(complete, deals=[first]), both)
        unresolved(dict(complete, deals=[first, dict(second, ticket=7013)]), both)
        unresolved(dict(complete, deals=[dict(first, volume=0.02), dict(second, volume=0.01)]), both)
        changed = dict(complete["history"][0], time_done_msc=T0 + 1)
        unresolved(dict(complete, history=[changed], deals=[first, dict(second, time_msc=T0 + 1)]), both)
        # Keep the same anchor, total and position, but replace a non-anchor
        # ticket between the journal proof and the first B3 publication.
        book.write_text(json.dumps(complete))
        child(root, "recover", revision="opening:proof", crash=True, at=T0 + 1)
        proof = path.read_bytes()
        book.write_text(json.dumps(dict(complete, deals=[first, dict(second, ticket=7013)])))
        disputed = child(root, "recover", at=T0 + 1)[-1]
        check(disputed[0] == "reconciling" and disputed[4:7] == ["0", "0", "30000000"], disputed)
        check(not list(Path(root, "journal").glob("opening_*/*/*.bin")))
        check(path.read_bytes() == proof)
        book.write_text(json.dumps(complete))
        for cmd in ("recover", action):
            final = child(root, cmd, "reverse", at=T0 + 1)[-1]
            check(final[0] == "filled" and final[4:7] == ["30000000", "30000000", "0"], final)
            audit(root, 1)


def future_deals():
    """Clock skew vetoes zero; only the same executions at catch-up can settle."""
    for ahead, state in ((1, 2), (7200000, 6)):
        with execution_case() as root:
            action = "nano:30000000"
            child(root, action, "placed-split", revision=10, crash=True, at=T0)
            path, = Path(root, "journal").glob("op-*.bin")
            receipt = path.read_bytes()
            book = Path(root, "broker.json")
            complete = json.loads(book.read_text())
            second, first = complete["deals"]
            order, = complete["history"]
            at = T0 + ahead
            second["time_msc"] = order["time_done_msc"] = at
            expected = [(7011, 7010, 10000000, T0), (7012, 7010, 20000000, at)]
            zero = dict(order, state=state, position_id=0, volume_current=0.03)
            for now, image in ((T0, complete),
                               (at, dict(complete, history=[zero], positions=[], deals=[])),
                               (at, dict(complete, deals=[first, dict(second, ticket=7013)]))):
                book.write_text(json.dumps(image))
                row = child(root, "recover", at=now)[-1]
                check(row[0] == "reconciling" and row[4:7] == ["0", "0", "30000000"], row)
                check(pending_image(path, receipt) == (False, expected))
                check(not list(path.parent.glob("opening_*/*/*.bin")))
            book.write_text(json.dumps(complete))
            for cmd in ("recover", action):
                row = child(root, cmd, at=at)[-1]
                check(row[0] == "filled" and row[4:7] == ["30000000", "30000000", "0"], row)
            audit(root, 1)


def unrelated_deals():
    """Foreign or unqualified rows are not observations of this operation."""
    with execution_case() as root:
        child(root, "nano:30000000", "placed-done", revision=10, crash=True, at=T0)
        path, = Path(root, "journal").glob("op-*.bin")
        original = path.read_bytes()
        book = Path(root, "broker.json")
        data = json.loads(book.read_text())
        deal, = data["deals"]
        order, = data["history"]
        foreign = dict(deal, order=888, position_id=888)
        for fields in (dict(type=1), dict(symbol="GBPUSD"), dict(entry=2),
                       dict(position_id=0), dict(volume=0.015), dict(volume=0.04),
                       dict(time_msc=T0 - DAY - 1), dict(time_msc=T0 + DAY + 1), foreign):
            image = dict(data, positions=[], history=[], deals=[dict(deal, **fields)])
            book.write_text(json.dumps(image))
            check(child(root, "recover", at=T0)[-1][0] == "reconciling", fields)
            check(pending_image(path, original) == (False, []), fields)
        terminal = dict(order, state=2, volume_current=0.03, position_id=0)
        position = dict(data["positions"][0], identifier=888, ticket=888)
        image = dict(data, history=[terminal], deals=[foreign], positions=[position])
        book.write_text(json.dumps(image))
        check(child(root, "recover", at=T0)[-1][0] == "reconciling")
        check(pending_image(path, original) == (False, []))
        book.write_text(json.dumps(dict(image, positions=[])))
        for _ in range(2):
            check(child(root, "recover", at=T0)[-1][0] == "cancelled")
        audit(root, 1)


def interrupted_observation():
    """Crash, I/O failure and lease loss cannot convert an unfinished read to zero."""
    for boundary in ("read-crash", "read-lease", "write-fail", "opening:witness"):
        with execution_case() as root:
            waiting = child(root, "nano:30000000", "placed", at=T0)[-1]
            path, = Path(root, "journal").glob("op-*.bin")
            original = path.read_bytes()
            after = boundary == "opening:witness"
            crashed = after or boundary == "read-crash"
            rows = child(root, "two-polls", "vanish-cancel", at=T0 + 1,
                         revision=boundary if after else 0, mutation="" if after else boundary,
                         crash=crashed)
            if not crashed:
                check(rows == [waiting, waiting], boundary, rows)
            if boundary == "write-fail":
                path.with_suffix(".bin.tmp").rmdir()  # only the empty test obstruction
            seen = [(7011, 7010, 30000000, T0 + 1)] if after else []
            check(pending_image(path, original) == (True, seen), boundary)
            for cmd in ("forge-proof", "recover", "next:10000000"):
                result = child(root, cmd, at=T0 + 1)[-1]
                check(result[0] == ("blocked" if cmd.startswith("next:") else "reconciling"), result)
                check(pending_image(path, original) == (True, seen))
            audit(root, 1)


def terminal_empty(root, at, state=2):
    """Move just the outstanding order to history without changing its remainder."""
    path = Path(root, "broker.json")
    data = json.loads(path.read_text())
    order, = data["orders"]
    data["orders"].clear()
    data["history"].append(dict(order, state=state, time_done_msc=at))
    path.write_text(json.dumps(data))


def account_pair(root, prior="cancel"):
    """A real completed chain precedes an accepted, still unexecuted OPEN."""
    reverse = prior == "reverse"
    first, second = ("next:", "nano:") if reverse else ("nano:", "next:")
    if prior == "close":
        check(child(root, first + "10000000", at=T0)[-1][0] == "filled")
        check(child(root, "close:2:10000000", at=T0 + 1)[-1][0] == "closed")
    else:
        for i, prefix in enumerate([first, "more:"] if prior == "several" else [first]):
            # A post-barrier unknown can also be reconciling, with no broker image.
            placed = child(root, prefix + "10000000", "placed", at=T0 + 2 * i)[-1]
            check(placed[0] == "reconciling" and placed[6:] == ["10000000", "10008", "1"],
                  "missing prior placement", prefix, i, placed)
            terminal_empty(root, T0 + 2 * i + 1)
            check(child(root, "recover", at=T0 + 2 * i + 1)[-1][0] == "cancelled")
    directory = Path(root, "journal")
    previous = set(directory.glob("op-*.bin"))
    cmd = second + "30000000"
    waiting = child(root, cmd, "placed", filling=0, at=T0 + 2000)[-1]
    check(waiting == ["reconciling", "7" if reverse else "8", "1",
                      "30000000", "0", "0", "30000000", "10008", "1"], waiting)
    path, = set(directory.glob("op-*.bin")) - previous
    return cmd, waiting, path, path.read_bytes()


def account_replay():
    """Read A for an older trade, then the contradictory B for the waiting order."""
    for scenario in ("vanish-cancel", "vanish-expire"):
        for armed in (False, True):
            for restart in (False, True):
                case = f"replay {scenario} armed={armed} restart={restart}"
                with execution_case(case) as root:
                    cmd, waiting, path, receipt = account_pair(root)
                    at = T0 + (4000 if armed else 2 * DAY)
                    if armed:
                        action = "refresh-only" if restart else "refresh-armed"
                        rows = child(root, action, mutation=scenario, at=at)
                    else:
                        action = "recover-only" if restart else "recover"
                        rows = child(root, action, scenario, at=at)
                    polls = [json.loads(line) for line in Path(root, "polls.jsonl").read_text().splitlines()]
                    check(len(polls) == (2 if restart else 4) and polls[0][-1] == [7010] and
                          polls[1] == ["time_msc", T0 - DAY, max(T0 + 2000 + DAY, at), [7021]], polls)
                    if not restart:
                        check(polls[2][-1] == [7010, 7020] and polls[3][-1] == [] and
                              polls[3][1] == T0 + 2000 - DAY, polls)
                    print("account replay", scenario, armed, restart, polls)
                    check(all(row == waiting for row in rows), rows)
                    seen = (False, [(7021, 7020, 30000000, at)])
                    check(pending_image(path, receipt) == seen)
                    check(child(root, "recover", at=at + 1)[-1] == waiting)
                    check(child(root, cmd, at=at + 2, filling=0)[-1] == waiting)
                    check(child(root, "more:10000000", at=at + 3)[0][0] == "blocked")
                    check(pending_image(path, receipt) == seen)
                    check(not list(path.parent.glob("opening_*/*/*.bin")))
                    audit(root, 2)


def account_controls():
    """Earlier closed positions, several predecessors and nonchronological TradeIds."""
    at = T0 + 2 * DAY
    with execution_case() as root:
        _, waiting, _, _ = account_pair(root)
        first, final = child(root, "two-polls", "vanish-cancel", mutation="restore-fill", at=T0 + 4000)
        check(first == waiting and final[0] == "filled" and final[4:7] == ["30000000", "30000000", "0"],
              first, final)
        check(child(root, "recover", at=T0 + 4000)[-1] == final)
        audit(root, 2)

    for when in (T0 + 4000, at):
        with execution_case() as root:
            _, waiting, path, receipt = account_pair(root)
            if when < T0 + DAY:
                check(child(root, "partial-history", at=when)[-1] == waiting)
            # The first read covers both original windows, yet even an otherwise
            # perfect image read for the previous trade cannot grant ownership.
            check(child(root, "recover-only", "first-execution", at=when) == [waiting])
            check(pending_image(path, receipt) == (False, [(7021, 7020, 30000000, when)]))
            check(not list(path.parent.glob("opening_*/*/*.bin")))
            if when < T0 + DAY:
                child(root, "recover", revision="opening:proof", crash=True, at=when)
            check(child(root, "recover", at=when)[-1][0] == "filled")
            audit(root, 2)

    for prior in ("close", "several", "reverse"):
        with execution_case() as root:
            cmd, waiting, path, receipt = account_pair(root, prior)
            calls = 2 if prior == "reverse" else 3
            order = 7000 + calls * 10
            b3 = {p: p.read_bytes() for p in path.parent.glob("opening_*/*/*.bin")}
            check(bool(b3) == (prior == "close"))
            check(child(root, "recover", "vanish-expire", at=at)[-1] == waiting)
            check(pending_image(path, receipt) == (False, [(order + 1, order, 30000000, at)]))
            check(child(root, "recover", at=at)[-1] == waiting)
            check(b3 == {p: p.read_bytes() for p in path.parent.glob("opening_*/*/*.bin")})
            # Only a complete, matching subsequent observation may publish B3.
            Path(root, "broker.json").write_bytes(Path(root, "complete.json").read_bytes())
            for action in ("recover", cmd):
                row = child(root, action, at=at, filling=0)[-1]
                check(row == ["filled", waiting[1], "1", "30000000", "30000000",
                              "30000000", "0", "10008", "1"], prior, row)
            audit(root, calls)

    for state in (2, 6):
        with execution_case() as root:
            account_pair(root)
            terminal_empty(root, at, state)
            if state == 6:
                # The same symbol, side, quantity and time but a different order.
                book = Path(root, "broker.json")
                data = json.loads(book.read_text())
                for side, ticket in enumerate((8000, 8010)):
                    data["history"].append(dict(data["history"][-1], type=side, state=4,
                                                ticket=ticket, position_id=8000, volume_current=0.0))
                    data["deals"].append(dict(ticket=ticket + 1, order=ticket, position_id=8000,
                        type=side, symbol="EURUSD", magic=0, entry=side, reason=0, volume=0.03,
                        price=1.2, profit=0.0, commission=0.0, swap=0.0, fee=0.0, time_msc=at, comment=""))
                book.write_text(json.dumps(data))
            check(child(root, "recover", at=at)[-1][:2] == ["cancelled", "8"])
            audit(root, 2)
            check(child(root, "more:10000000", at=at)[-1][:2] == ["filled", "9"])
            audit(root, 3)


def account_interruptions():
    """Fail before the initial history query and on each side of the witness CAS."""
    at = T0 + 2 * DAY
    for boundary in ("marker", "read-crash", "read-throw", "read-lease", "write-fail", "opening:witness"):
        with execution_case() as root:
            _, waiting, path, receipt = account_pair(root)
            if boundary == "marker":
                obstruction = path.with_suffix(".bin.tmp")
                obstruction.mkdir()
                check(child(root, "recover", "vanish-cancel", at=at)[-1] == waiting)
                check(not Path(root, "polls.jsonl").exists() and path.read_bytes() == receipt)
                obstruction.rmdir()
                check(child(root, "recover", at=at)[-1] == waiting)
                check(pending_image(path, receipt) == (False, [(7021, 7020, 30000000, at)]))
            else:
                after = boundary == "opening:witness"
                crash = after or boundary == "read-crash"
                rows = child(root, "recover", "vanish-cancel", at=at, crash=crash,
                             revision=boundary if after else 0, mutation="" if after else boundary)
                if not crash:
                    check(rows == [waiting, waiting], boundary, rows)
                if boundary == "write-fail":
                    for obstruction in path.parent.glob("op-*.bin.tmp"):
                        obstruction.rmdir()
                polls = Path(root, "polls.jsonl").read_text().splitlines()
                check(len(polls) == 2 and json.loads(polls[-1])[-1] == [7021], boundary, polls)
                seen = [(7021, 7020, 30000000, at)] if after else []
                check(pending_image(path, receipt) == (True, seen), boundary)
            check(child(root, "recover", at=at)[-1] == waiting, boundary)
            check(child(root, "more:10000000", at=at)[0][0] == "blocked")
            Path(root, "broker.json").write_bytes(Path(root, "complete.json").read_bytes())
            final = child(root, "recover", at=at)[-1]
            check(final[0] == "filled" and final[4:7] == ["30000000", "30000000", "0"], boundary, final)
            audit(root, 2)


def late_entry(root, index, at, order=7010):
    """Only this history read carries the old execution; all later responses omit it."""
    deal = dict(ticket=order + 1, order=order, position_id=order, type=0, symbol="EURUSD",
                magic=0, entry=0, reason=0, volume=0.03, price=1.2, profit=0.0,
                commission=0.0, swap=0.0, fee=0.0, time_msc=at, comment="")
    Path(root, "late.json").write_text(json.dumps(dict(deal=deal, read=index)))


def disputed_zero():
    """A late deal for a terminal receipt can only make the account unresolved."""
    at = T0 + 5000
    with execution_case() as root:
        _, waiting, _, _ = account_pair(root)
        trace = Path(root, "dispatch.log")
        previous = len(trace.read_text())
        check(child(root, "idle-polls", "retry-marker", at=at) == [waiting] * 2)
        log = trace.read_text()[previous:]
        check(len(Path(root, "reads.jsonl").read_text().splitlines()) == 7)
        # Two writes for historical replay; one pair for all six direct polls.
        check(log.count("commit trade=7 ") == 4, log)
        first, stale = child(root, "stale-guard", at=at + 1)
        check(first == waiting and stale[:2] == ["conflict", "7"], first, stale)
        check(child(root, "recover", at=at + 2)[-1] == stale)
        audit(root, 2)

    expected = ["conflict", "7", "1", "30000000", "0", "0", "0", "10008", "1"]
    witness = [(7011, 7010, 30000000, at)]
    for boundary in ("clean", "opening:guard", "read-crash", "read-lease", "read-throw",
                     "write-fail", "opening:dispute", "first-check", "second-check", "inner"):
        with execution_case() as root:
            action = "nano:30000000"
            child(root, action, "placed", at=T0)
            terminal_empty(root, at, 6 if boundary == "clean" else 2)
            check(child(root, "recover", at=at)[-1][0] == "cancelled")
            path, = Path(root, "journal").glob("op-*.bin")
            original = path.read_bytes()
            # Two historical reads, two pre-dispatch samples, then the nested reconciliation worker.
            index = {"first-check": 3, "second-check": 4, "inner": 5}.get(boundary, 1)
            late_entry(root, index, at)
            stop = boundary.startswith("opening:")
            crash = stop or boundary == "read-crash"
            mutation = boundary if boundary.startswith("read-") or boundary == "write-fail" else ""
            rows = child(root, "next:10000000" if index > 1 else "recover", "late-zero",
                         boundary if stop else 0, mutation, crash, at=at + 2)
            if not crash:
                check(rows[-1] == expected, boundary, rows)
            if boundary == "write-fail":
                path.with_suffix(".bin.tmp").rmdir()
            log = Path(root, "reads.jsonl")
            reads = [json.loads(row) for row in log.read_text().splitlines()] if log.exists() else []
            if boundary == "opening:guard":
                check(not reads)
            else:
                check(len(reads) == index and 7011 in reads[-1], boundary, reads)
            confirmed = boundary in ("clean", "opening:dispute") or index > 1
            check(pending_image(path, original, True) == ((False, witness) if confirmed else (True, [])))
            protected = path.read_bytes()
            for cmd in ("recover", "forge-proof", action, "more:10000000", "close:2:10000000", "cancel:2"):
                check(child(root, cmd, at=at + 3) == [expected] * 2, boundary, cmd)
                check(path.read_bytes() == protected)
            check(not list(path.parent.glob("opening_*/*/*.bin")))
            calls = 2 if boundary == "inner" else 1
            check(Path(root, "dispatch.log").read_text().count("fake order_send entered") == calls)
            audit(root, calls)

    for action, index in (("close:2:10000000", 3), ("cancel:2", 2)):
        with execution_case() as root:
            # Reverse TradeId order. H is 8; CLOSE / REMOVE belong to 7.
            child(root, "next:30000000", "placed", at=T0)
            terminal_empty(root, at)
            check(child(root, "recover", at=at)[-1][:2] == ["cancelled", "8"])
            cancel = action == "cancel:2"
            policy = dict(mode=3, filling=2) if cancel else {}
            entry = "placed-partial" if cancel else "placed-done"
            row = child(root, "nano:30000000", entry, at=at + 1, **policy)[-1]
            check(row[0] == ("partial" if cancel else "filled"), row)
            late_entry(root, index, at)
            result = child(root, action, "late-zero", at=at + 2, **policy)[0]
            check(result == ["conflict", "8"] + expected[2:], result)
            check(child(root, "recover", at=at + 3)[-1] == result)
            check(len(Path(root, "reads.jsonl").read_text().splitlines()) == index)
            check(Path(root, "dispatch.log").read_text().count("fake order_send entered") == 2)
            audit(root, 2)

    with execution_case() as root:
        account_pair(root)
        terminal_empty(root, at)
        check(child(root, "recover", at=at)[-1][:2] == ["cancelled", "8"])
        late_entry(root, 1, at, 7020)
        child(root, "recover", "late-zero", revision="opening:dispute", crash=True, at=at + 1)
        check(child(root, "recover", at=at + 2)[-1] == ["conflict", "8"] + expected[2:])
        audit(root, 2)


def order_first():
    """The broker's order is immutable; only fresh complete history can add a deal."""
    action = "nano:30000000"
    late = T0 + 2 * DAY
    disappearing_deal()
    cumulative_observations()
    unrelated_deals()
    future_deals()
    interrupted_observation()
    with execution_case() as root:
        row = child(root, action, "placed", at=T0)[-1]
        check(row[0] == "reconciling" and row[-2:] == ["10008", "1"], row)
        check(child(root, "recover", at=T0)[-1] == row)
        for operation in (action, "close:2:10000000", "cancel:2", "next:10000000"):
            check(child(root, operation, at=late)[0][0] in ("blocked", "reconciling"))
        path, = Path(root, "journal").glob("op-*.bin")
        before = path.read_bytes()
        check(struct.unpack_from("<I", before, 8) == (11,))
        start = before.index(b'{"retcode":')
        echo = before[start:before.index(b"}}", start) + 2]
        check(json.loads(echo)["deal"] == 0 and json.loads(echo)["order"] == 7010)
        filled = child(root, "recover", "first-execution", at=late)[-1]
        check(filled[0] == "filled" and filled[4:7] == ["30000000", "30000000", "0"], filled)
        check(echo in path.read_bytes() and child(root, action, at=late)[-1] == filled)
        check(child(root, "forge-proof", at=late)[-1] == filled)
        audit(root, 1)
        check(child(root, "close:2:30000000", at=late)[-1][0] == "closed")
        audit(root, 2)

    for boundary in (9, 10, 11, 12, 13, "opening:proof",
                     "opening:fact", "opening:prepare", "opening:publish"):
        with execution_case() as root:
            child(root, action, "placed-split", revision=boundary, crash=True, at=T0)
            # Revision 12 has entered reconciliation but has no proof yet.
            first = "forge-proof" if boundary == 12 else "recover"
            for operation in (first, action):
                row = child(root, operation, "reverse", at=late)[-1]
                check(row[0] == "filled" and row[4:6] == ["30000000", "30000000"], boundary, row)
                audit(root, 1)

    with execution_case() as root:
        policy = dict(mode=3, filling=2)
        partial = child(root, action, "placed-partial", at=T0, **policy)[-1]
        check(partial[0] == "partial" and partial[4:8] == ["10000000", "10000000", "20000000", "10008"],
              partial)
        expanded = child(root, "recover", "late-return", at=late, **policy)[-1]
        check(expanded[0] == "partial" and expanded[4:7] == ["20000000", "20000000", "10000000"],
              expanded)
        audit(root, 1)
        for operation in ("cancel:2", "recover"):
            result = child(root, operation, at=late, **policy)[-1]
            check(result[0] == "cancelled" and result[5:7] == ["20000000", "0"], result)
            audit(root, 2)

    for scenario in ("placed-timeout", "placed-echo", "placed-external",
                     "placed-volume", "placed-overfill"):
        with execution_case() as root:
            child(root, action, scenario, at=T0)
            row = child(root, action, at=late)[-1]
            check(row[0] == "reconciling" and row[4:6] == ["0", "0"], row)
            audit(root, 1)

    with execution_case() as root:
        child(root, action, "placed-done", revision=10, crash=True, at=T0)
        path, = Path(root, "journal").glob("op-*.bin")
        pending = path.read_bytes()
        book = Path(root, "broker.json")
        baseline = book.read_text()
        foreign = child(root, "recover", "account", at=T0)[-1]
        check(foreign[0] in ("conflict", "reconciling", "unavailable") and
              foreign[5] == "0" and path.read_bytes() == pending, foreign)
        expected = (False, [(7011, 7010, 30000000, T0)])
        for scenario in ("foreign-order", "entry-missing", "inout", "external", "extra", "late"):
            result = child(root, "recover", scenario, at=T0)[-1]
            check(result[0] == "reconciling" and pending_image(path, pending) == expected, scenario, result)
        future = json.loads(baseline)
        future["history"][0]["time_done_msc"] = T0 + 1
        book.write_text(json.dumps(future))
        check(child(root, "recover", at=T0)[-1][0] == "reconciling" and
              pending_image(path, pending) == expected)
        for collection, fields in (
                ("deals", dict(order=123)), ("deals", dict(position_id=888)),
                ("deals", dict(type=1)), ("deals", dict(symbol="GBPUSD")),
                ("deals", dict(volume=0.04)), ("deals", dict(volume=0.015)),
                ("deals", dict(time_msc=T0 - 1)), ("deals", dict(time_msc=T0 + 1)),
                ("history", dict(time_setup_msc=T0 - DAY - 1)),
                ("history", dict(volume_initial=0.04)), ("history", dict(type_filling=2))):
            data = json.loads(baseline)
            data[collection][0].update(fields)
            book.write_text(json.dumps(data))
            result = child(root, "recover", at=late)[-1]
            check(result[0] == "reconciling" and pending_image(path, pending) == expected, fields, result)
        book.write_text(baseline)
        child(root, "recover", revision="opening:proof", crash=True, at=late)
        proof = path.read_bytes()
        check(proof != pending)
        data = json.loads(baseline)
        data["deals"][0]["ticket"] += 1
        book.write_text(json.dumps(data))
        check(child(root, "recover", at=late)[-1][5] == "0")
        book.write_text(baseline)
        check(child(root, action, at=late)[-1][0] == "filled")
        audit(root, 1)

    for state, reused in ((None, False), (2, False), (4, False), (6, False), (2, True)):
        with execution_case() as root:
            # Keep even the setup, price policy and exact volume indistinguishable.
            child(root, action, "placed", at=late if reused else T0)
            book = Path(root, "broker.json")
            data = json.loads(book.read_text())
            order = data["orders"].pop()
            if state is not None:
                data["history"].append(dict(order, state=state, time_done_msc=late))
            book.write_text(json.dumps(data))
            for operation in ("recover", action):
                row = child(root, operation, at=late)[-1]
                expected = "cancelled" if state in (2, 6) else "reconciling"
                check(row[0] == expected and row[4:6] == ["0", "0"] and row[-2] == "10008", row)
                audit(root, 1)
            if reused:
                for operation in ("next:30000000", "recover"):
                    row = child(root, operation, "placed-reused", at=late)[-1]
                    check(row[:3] == ["reconciling", "8", "1"], row)
                audit(root, 2)
            elif expected == "cancelled":
                for operation in ("next:10000000", "recover"):
                    row = child(root, operation, at=late)[-1]
                    check(row[:3] == ["filled", "8", "1"], row)
                audit(root, 2)


def journal_formats():
    """Rewrite individual fields without relying on a checksum failure."""
    header = struct.Struct("<8sIQQ")

    def frame(version, data):
        checksum = 1469598103934665603
        for value in data:
            checksum = ((checksum ^ value) * 1099511628211) % (1 << 64)
        return header.pack(b"MT5JNL01", version, len(data), checksum) + data

    def image(root, version):
        path, = [p for p in Path(root, "journal").glob("op-*.bin")
                 if header.unpack_from(p.read_bytes())[1] == version]
        original = path.read_bytes()
        data = bytearray(original[header.size:])
        check(frame(version, data) == original, "fixture header drift")
        return path, data

    with execution_case() as root:
        child(root, "open")
        path, data = image(root, 8)
        path.write_bytes(frame(7, data[:-4]))
        for action in ("recover", "open"):
            check(child(root, action)[-1][:6] == ["filled", "7", "1", "1", "1", "1"])
        audit(root, 1)

    with execution_case() as root:
        check(child(root, "nano:30000000", "reject")[-1][0] == "rejected")
        path, data = image(root, 8)
        check(child(root, "next:10000000")[-1][0] == "filled")
        check(data.count(b"10006") == 1, "expected one rejection code in the receipt")
        path.write_bytes(frame(8, data.replace(b"10006", b"10009")))
        replay = child(root, "recover")[-1]
        check(replay[0] == "conflict", replay)
        path.write_bytes(frame(8, data))
        check(child(root, "recover")[-1][:3] == ["filled", "8", "1"])
        audit(root, 2)

    # A key orders terminal trades deterministically; it is not a timestamp.
    with execution_case() as root:
        check(child(root, "next:10000000", "reject")[-1][:3] == ["rejected", "8", "1"])
        check(child(root, "nano:10000000")[-1][0] == "filled")
        check(child(root, "recover")[-1][:3] == ["filled", "7", "1"])
        check(child(root, "close:2:10000000")[-1][0] == "closed")
        check(child(root, "recover")[-1][:3] == ["rejected", "8", "1"])
        audit(root, 3)

    with execution_case() as root:
        action = "nano:30000000"
        check(child(root, action, "placed-split", at=T0)[-1][0] == "filled")
        path, witnessed = image(root, 12)
        suffix = struct.Struct("<IIQQQqQQQq")
        known = (0, 2, 7011, 7010, 10000000, T0, 7012, 7010, 20000000, T0)
        check(witnessed.endswith(suffix.pack(*known)), "unexpected v12 suffix")
        data = witnessed[:-suffix.size]
        proof = struct.Struct("<IQQQqq")
        anchor = proof.unpack_from(data, len(data) - proof.size)
        check(anchor == (1, 7011, 7010, 10000000, T0, T0), anchor)
        cases = [(13, witnessed), (11, witnessed), (12, data), (12, witnessed[:-1]),
                 (12, data + struct.pack("<II", 0, 0)), (12, witnessed + b"\0"),
                 (8, data[:-proof.size]), (11, data[:-1]),
                 (11, data.replace(b'"retcode": 10008', b'"retcode": 10012')),
                 (11, data.replace(b'"order": 7010', b'"order": 7020', 1))]
        for field, value in ((0, 1), (0, 2), (1, 1), (1, 4097), (2, 7010), (2, 0),
                             (3, 0), (4, 0), (5, T0 - 1), (6, 7011), (6, 7013),
                             (7, 888), (8, 15000000), (8, 30000000), (9, -1), (9, T0 + 1)):
            changed = list(known)
            changed[field] = value
            cases.append((12, data + suffix.pack(*changed)))
        for field, value in ((0, 99), (0, 0), (1, 0), (1, 7012), (2, 7015),
                             (3, 0), (3, 20000000), (4, T0 - 1), (5, T0 + 1)):
            changed = list(anchor)
            changed[field] = value
            cases.append((11, data[:-proof.size] + proof.pack(*changed)))
        for index, (outer, altered) in enumerate(cases):
            check(outer != 11 or data != altered, "unchanged v11 fixture", index)
            path.write_bytes(frame(outer, altered))
            result = child(root, "recover", at=T0 + DAY)[-1]
            check(result[0] in ("failed", "conflict"), index, result)
            audit(root, 1)
        for version, valid in ((11, data), (12, witnessed)):
            path.write_bytes(frame(version, valid))
            check(child(root, action, at=T0 + DAY)[-1][0] == "filled")
            audit(root, 1)

    with execution_case() as root:
        child(root, "nano:30000000", "placed", at=T0)
        terminal_empty(root, T0 + 1)
        check(child(root, "recover", at=T0 + 1)[-1][0] == "cancelled")
        path, data = image(root, 11)
        marker = struct.pack("<II", 1, 0)
        seen = struct.pack("<IIQQQq", 0, 1, 7011, 7010, 30000000, T0 + 1)
        for version, suffix in ((12, marker), (12, seen), (14, seen), (13, b""),
                                (13, struct.pack("<II", 0, 0)), (13, seen[:-1]),
                                (13, struct.pack("<I", 1) + seen[4:]),
                                (13, struct.pack("<IIQQQq", 0, 1, 7011, 7010, 15000000, T0))):
            path.write_bytes(frame(version, data + suffix))
            check(child(root, "recover", at=T0 + 2)[-1][0] == "failed", version, suffix)
        for suffix in (marker, seen):
            path.write_bytes(frame(13, data + suffix))
            check(child(root, "forge-proof", at=T0 + 2)[-1][0] == "conflict")
        audit(root, 1)

    for version in (8, 9, 10):
        with execution_case() as root:
            if version == 10:
                check(child(root, "nano:30000000", "return-partial", mode=3, filling=2)[-1][0] == "partial")
                removed = child(root, "cancel:2", mode=3, filling=2)[-1]
                check(removed[0] == "cancelled", "v10 seed not settled", removed)
            else:
                child(root, "nano:30000000")
                if version == 9:
                    child(root, "close:2:10000000")
            calls = 1 if version == 8 else 2
            audit(root, calls)
            path, data = image(root, version)
            cases = [(11, data)]
            if version == 8:
                cases += [(7, data[:-4]), (8, data[:-4] + struct.pack("<I", 2))]
            elif version == 9:
                cases += [(9, data[:-16] + struct.pack("<Q", 20000000) + data[-8:])]
            else:
                cases += [(8, data), (10, data[:-4] + struct.pack("<I", 1))]
            payload = data.index(b"MT5TOPEN")
            for offset, value in ((8, 99), (16, 1)):
                altered = data.copy()
                struct.pack_into("<I", altered, payload + offset, value)
                cases.append((version, altered))
            for index, (outer, altered) in enumerate(cases):
                path.write_bytes(frame(outer, altered))
                result = child(root, "recover")[-1]
                check(result[0] == "failed", version, index, result)
                audit(root, calls)
            path.write_bytes(frame(version, data))
            check(child(root, "recover")[-1][0] == ("cancelled" if version == 10 else "filled"))
            audit(root, calls)


def publication_interruptions():
    for boundary in ("fact", "prepare", "publish"):
        with execution_case() as root:
            child(root, "nano:30000000", "split", revision="opening:" + boundary, crash=True)
            audit(root, 1)
            for action in ("recover", "nano:30000000"):
                row = child(root, action, "reverse")[-1]
                check(row[:6] == ["filled", "7", "1", "30000000", "30000000", "30000000"], row)
                audit(root, 1)
            check(child(root, "close:2:30000000")[-1][0] == "closed")
            audit(root, 2)


def receipt_echo():
    with execution_case() as root:
        check(child(root, "nano:30000000", "named")[-1][0] == "filled")
        check(child(root, "recover")[-1][0] == "filled")
        check(child(root, "close:2:30000000", "named")[-1][0] == "closed")
        check(child(root, "recover")[-1][0] == "closed")
        audit(root, 2)
    with execution_case() as root:
        row = child(root, "nano:30000000", "foreign-echo")[-1]
        check(row[0] == "reconciling" and row[5] == "0", row)
        check(child(root, "recover")[-1][0] == "reconciling")
        audit(root, 1)


def incomplete_evidence():
    # A result-bound deal proves neither a matching order nor the current position.
    for scenario in ("external", "extra", "type-missing", "foreign-order", "wrong-policy"):
        with execution_case() as root:
            row = child(root, "nano:30000000", scenario)[-1]
            check(row[0] in ("reconciling", "conflict") and row[5] == "0", scenario, row)
            check(child(root, "recover")[-1][0] == "filled")
            audit(root, 1)
    for scenario in ("type-missing", "entry-missing", "foreign-order", "wrong-policy"):
        with execution_case() as root:
            check(child(root, "nano:30000000")[-1][0] == "filled")
            recovered = child(root, "recover", scenario)[-1]
            check(recovered[0] == "conflict", scenario, recovered)
            child(root, "close:2:10000000", scenario)
            audit(root, 1)


def round_trip():
    for opening in ("nano", "sell"):
        for margin in ("ok", "netting"):
            with execution_case() as root:
                opened = child(root, opening + ":30000000", margin)[-1]
                check(opened[0] == "filled", opened)
                reduced = child(root, "close:2:10000000", margin)[-1]
                check(reduced[0:6] == ["filled", "7", "2", "10000000",
                                       "10000000", "20000000"], reduced)
                recovered = child(root, "recover", margin)[-1]
                check(recovered[:7] == reduced[:7], recovered, reduced)
                child(root, "close:2:10000000", margin)
                check(child(root, "close:2:20000000", margin)[0][0] == "conflict")
                check(child(root, "close:3:30000000", margin)[0][0] == "blocked")
                audit(root, 2)
                closed = child(root, "close:3:20000000", margin)[-1]
                check(closed[0] == "closed" and closed[5] == "0", closed)
                check(child(root, "recover", margin)[-1][0] == "closed")
                calls = audit(root, 3)
                for request, lots in zip(calls[1:], (0.01, 0.02)):
                    check(request == dict(action=1, type=int(opening != "sell"),
                                         type_filling=1, symbol="EURUSD", volume=lots,
                                         position=7110), request)
                check(child(root, "next:10000000", margin)[-1][:2] == ["filled", "8"])
                check(child(root, "recover", margin)[0][1] == "8")
                audit(root, 4)


def delayed_probes():
    """A slow account check must not outlive the sealed capabilities or confirmed quote."""
    for scenario in ("slow-admission", "slow-transport", "aging-quote"):
        with execution_case() as root:
            command = "nano:30000000"
            row = child(root, command, scenario, mode=3, filling=2)[0]
            check(Path(root, "delayed").exists(), "did not reach the delayed probe", scenario, row)
            before = scenario == "slow-admission"
            expected = "blocked" if before else "reconciling"
            check(row[0] == expected and row[-2:] == ["0", "0" if before else "1"], scenario, row)
            trace = Path(root, "dispatch.log").read_text(encoding="utf-8")
            check(("admission=deadline" if before else "transport=deadline") in trace and
                  "fake order_send entered" not in trace and "result=1" not in trace, trace)
            for action in ("recover", command):
                check(child(root, action, mode=3, filling=2)[-1][0] == expected)
            audit(root, 0)


def transport_boundaries():
    """Distinguish no call, a failed first fake write and an untrustworthy persisted request."""
    for reason in ("account_mismatch", "python_exception", "invalid_result"):
        with execution_case() as root:
            if reason == "python_exception":
                Path(root, "broker.tmp").mkdir()
            opts = dict(mode=0, filling=2, deviation=0)
            command = "nano:30000000"
            scenario = "transport-account" if reason == "account_mismatch" else "rejection-with-fill"
            row = child(root, command, scenario, **opts)[0]
            check(row[0] == "reconciling" and row[-2:] == ["0", "1"], row)
            for action in ("recover", command):
                check(child(root, action, **opts)[-1] == row)
            trace = Path(root, "dispatch.log").read_text(encoding="utf-8")
            entered = reason != "account_mismatch"
            saved = reason == "invalid_result"
            check(trace.count("fake broker write failed:") == int(reason == "python_exception"), trace)
            check(trace.count("fake order_send entered") == int(entered) and
                  trace.count("fake request saved") == int(saved) and
                  ("account_matches=3/3" if entered else "account_matches=2/3") in trace and
                  "transport=" + reason in trace and "result=1" not in trace, trace)
            audit(root, int(saved))


def minimum_remainder():
    """Do not strand less than the broker's minimum by a voluntary partial reduction."""
    with execution_case() as root:
        check(child(root, "nano:30000000", "minimum")[-1][0] == "filled")
        reduced = child(root, "close:2:20000000", "minimum")[0]
        check(reduced[0] == "invalid" and reduced[5] == "30000000", reduced)
        audit(root, 1)
        check(child(root, "close:2:30000000", "minimum")[-1][0] == "closed")
        audit(root, 2)


def directional_permissions():
    """A proved exit is not an opposite OPEN. REMOVE has no direction of its own."""
    for mode, opening, wrong in ((1, "nano", "sell"), (2, "sell", "nano")):
        with execution_case() as root:
            for denied, side in ((mode, wrong), (3, opening), (0, opening)):
                check(child(root, side + ":30000000", trade_mode=denied)[0][0] == "invalid")
            audit(root, 0)
            check(child(root, opening + ":30000000", trade_mode=mode)[-1][0] == "filled")
            check(child(root, "close:2:10000000", trade_mode=0)[0][0] == "invalid")
            check(child(root, "close:2:10000000", trade_mode=mode)[-1][5] == "20000000")
            check(child(root, "close:3:20000000", trade_mode=3)[-1][0] == "closed")
            check(child(root, "recover", trade_mode=3)[-1][0] == "closed")
            audit(root, 3)
        opts = dict(mode=3, filling=2, trade_mode=mode)
        with execution_case() as root:
            check(child(root, opening + ":30000000", **opts)[-1][0] == "filled")
            partial = child(root, "close:2:30000000", "return-partial", **opts)[-1]
            check(partial[0] == "partial" and partial[5] == "20000000", partial)
            opts["trade_mode"] = 3
            check(child(root, "cancel:3", **opts)[-1][0] == "cancelled")
            check(child(root, "close:4:20000000", **opts)[-1][0] == "closed")
            check(child(root, "recover", **opts)[-1][0] == "closed")
            audit(root, 4)
    with execution_case() as root:
        check(child(root, "nano:30000000", mutation="close-only")[0][0] == "blocked")
        audit(root, 0)
    with execution_case() as root:
        child(root, "nano:30000000")
        check(child(root, "close:2:30000000", mutation="disabled")[0][0] == "blocked")
        audit(root, 1)


def close_failures():
    with execution_case() as root:
        child(root, "nano:30000000")
        partial = child(root, "close:2:30000000", "ioc-close")[-1]
        check(partial[0] == "partial" and partial[4:6] == ["10000000", "20000000"], partial)
        check(child(root, "recover")[-1][0] == "partial")
        check(child(root, "close:3:20000000")[-1][0] == "closed")
        audit(root, 3)
    for scenario in ("mixed", "extra", "external", "inout", "ticket", "step", "reject",
                     "netting", "none", "exception", "malformed", "late-close", "entered", "lost-close"):
        with execution_case() as root:
            check(child(root, "nano:30000000")[-1][0] == "filled")
            interrupted = scenario in ("entered", "lost-close")
            row = child(root, "close:2:30000000", scenario, crash=interrupted)
            if scenario in ("mixed", "extra", "external", "inout", "step", "netting"):
                check(row[-1][0] in ("conflict", "blocked"), scenario, row)
                audit(root, 1)
                continue
            if scenario == "ticket":
                check(row[-1][0] == "closed", row)
                check(audit(root, 2)[-1]["position"] == 7887)
            elif scenario == "reject":
                check(row[0][0] == "rejected" and row[0][5] == "30000000")
                check(child(root, "recover")[-1][5] == "30000000")
                check(child(root, "close:3:30000000")[-1][0] == "closed")
                audit(root, 3)
            else:
                if not interrupted:
                    check(row[-1][0] == "reconciling", row)
                restored = child(root, "recover")[-1]
                check(restored[0] == ("closed" if scenario == "late-close" else "reconciling"),
                      restored)
                child(root, "close:2:30000000")
                audit(root, 2)
    for revision in (1, 5, 7, 8, 9, 12):
        with execution_case(f"close crash revision={revision}") as root:
            opened = child(root, "sell:30000000")[-1]
            check(opened[0] == "filled", "missing sell setup", revision, opened)
            child(root, "close:2:10000000", revision=revision, crash=True)
            expected = "blocked" if revision < 7 else "reconciling" if revision < 9 else "filled"
            restored = child(root, "recover")[-1]
            check(restored[0] == expected, revision, restored)
            child(root, "close:2:10000000")
            audit(root, 1 + int(revision >= 9))
    for mutation in ("ticket", "extra", "lease", "step"):
        with execution_case() as root:
            child(root, "nano:30000000")
            rejected = child(root, "close:2:10000000", mutation=mutation)[0]
            check(rejected[0] in ("blocked", "conflict") and rejected[-2:] == ["0", "0"], rejected)
            audit(root, 1)


def missing_evidence():
    # A terminal IOC remainder cannot become FILLED without new execution facts.
    results = []
    for closing in (False, True):
        with execution_case() as root:
            if closing:
                child(root, "nano:30000000")
            partial = child(root, "close:2:30000000" if closing else "nano:30000000",
                            "ioc-close" if closing else "ioc")[-1]
            check(partial[0] == "partial" and partial[6] == "0", partial)
            book = Path(root, "broker.json")
            data = json.loads(book.read_text(encoding="utf-8"))
            data["history"][-1].update(state=4, volume_current=0.0)
            book.write_text(json.dumps(data), encoding="utf-8")
            replay = child(root, "recover")[-1]
            reduction = child(root, f"close:{3 if closing else 2}:10000000")[-1]
            results.append((replay[0], reduction[0], len(Path(root, "calls.txt").read_text().splitlines())))
    check(results == [("conflict", "conflict", 1), ("conflict", "conflict", 2)], results)
    for pattern in ("open-*", "alloc-*"):
        with execution_case() as root:
            check(child(root, "nano:30000000")[-1][0] == "filled")
            evidence, = [p for p in Path(root, "journal").rglob(pattern) if p.is_file()]
            held = Path(root, "withheld")
            evidence.rename(held)
            check(child(root, "close:2:10000000")[-1][0] == "conflict")
            audit(root, 1)
            held.rename(evidence)
            check(child(root, "close:2:10000000")[-1][5] == "20000000")
            audit(root, 2)
    with execution_case() as root:
        child(root, "nano:30000000")
        child(root, "close:2:10000000")
        book = Path(root, "broker.json")
        data = json.loads(book.read_text(encoding="utf-8"))
        data["deals"][-1]["ticket"] += 12
        book.write_text(json.dumps(data), encoding="utf-8")
        check(child(root, "close:3:10000000")[-1][0] == "conflict")
        audit(root, 2)


def returned(mode, deviation):
    """Partial and full late execution on both sides of the isolated trade."""
    for closing in (False, True):
        opts = dict(mode=mode, deviation=deviation, filling=2, at=T0)
        with execution_case() as root:
            if closing:
                check(child(root, "nano:30000000", **opts)[-1][0] == "filled")
            action = "close:2:30000000" if closing else "nano:30000000"
            row = child(root, action, "return-partial", **opts)[-1]
            check(row[0] == "partial" and row[4:7] == [
                "10000000", "20000000" if closing else "10000000", "20000000"], row)
            if not closing and mode == 3:
                check(child(root, "terminal-order", **opts)[-1] == row)
            opts["at"] = T0 + 2 * DAY
            check(child(root, "recover", **opts)[-1][:7] == row[:7], row)
            check(child(root, "close:3:10000000", **opts)[0][0] == "blocked")
            increase = child(root, "recover", "late-return", **opts)[-1]
            check(increase[0] == "partial" and increase[4:7] == [
                "20000000", "10000000" if closing else "20000000", "10000000"], increase)
            check(child(root, action, **opts)[-1][:7] == increase[:7], increase)
            audit(root, 2 if closing else 1)
            opts["at"] = T0 + 32 * DAY
            final = child(root, "recover", "late-return", **opts)[-1]
            check(final[0] == ("closed" if closing else "filled") and
                  final[4:7] == ["30000000", "0" if closing else "30000000", "0"], final)
            check(child(root, "recover", **opts)[-1][:7] == final[:7], final)
            check(child(root, action, **opts)[-1][:7] == final[:7], final)
            audit(root, 2 if closing else 1)
            for record in Path(root, "journal").glob("op-*.bin"):
                check(record.read_bytes().count(struct.pack("<qq", T0 - DAY, T0 + DAY)) == 2,
                      "observation rewrote the original order/deal window")
            if not closing:
                check(child(root, "close:2:30000000", **opts)[-1][0] == "closed")
            audit(root, 2)
            check(child(root, "next:10000000", **opts)[-1][:2] == ["filled", "8"])
            audit(root, 3)


def late_evidence():
    """Keep the original anchor, causality and full ticket set across a delayed fill."""
    for boundary in ("fact", "prepare", "publish"):
        with execution_case() as root:
            opts = dict(mode=3, filling=2, at=T0)
            initial = child(root, "nano:30000000", "return-partial", **opts)[-1]
            check(initial[0] == "partial", initial)
            fact, = Path(root, "journal").rglob("open-*.bin")
            retained = fact.read_bytes()
            opts["at"] = T0 + 4 * DAY
            child(root, "recover", "late-return", revision="opening:" + boundary,
                  crash=True, **opts)
            recovered = child(root, "recover", "reverse", **opts)[-1]
            check(recovered[4:7] == ["20000000", "20000000", "10000000"], recovered)
            check(fact.read_bytes() == retained, "first receipt was rewritten")
            check(child(root, "recover", **opts)[-1] == recovered)
            audit(root, 1)

    for closing in (False, True):
        opts = dict(mode=3, filling=2, at=T0)
        with execution_case() as root:
            if closing:
                child(root, "nano:30000000", **opts)
            parent = "close:2:30000000" if closing else "nano:30000000"
            child(root, parent, "return-partial", **opts)
            opts["at"] = T0 + 2 * DAY
            partial = child(root, "recover", "late-return", **opts)[-1]
            check(partial[0] == "partial" and partial[4] == "20000000", partial)
            opts["at"] = T0 + 9 * DAY
            # Stop after the last broker execution, before the next observation.
            child(root, "before", "late-return", crash=True, **opts)
            book = Path(root, "broker.json")
            valid = book.read_bytes()

            def evidence():
                return {p: p.read_bytes() for p in Path(root, "journal").rglob("*.bin")
                        if p.name.startswith(("open-", "alloc-", "prep-", "op-"))}

            committed = evidence()
            if not closing:
                # The broker still reports the full set. Do not recreate a lost
                # admission receipt for a deal that the journal already settled.
                prior = next(p for p in committed if p.name.startswith("open-"))
                isolated = prior.rename(Path(root, "retained.bin"))
                rejected = child(root, "recover", **opts)[-1]
                check(rejected[0] in ("partial", "conflict") and rejected[4:7] == partial[4:7],
                      "missing admission receipt", rejected)
                check(evidence() == {p: data for p, data in committed.items() if p != prior})
                isolated.rename(prior)
                audit(root, 1)
            for kind, index, change in (
                    ("deals", -2, None),
                    ("deals", -1, dict(position_id=888)),
                    ("deals", -1, dict(order=888)),
                    ("deals", -1, dict(entry=2)),
                    ("deals", -2, dict(ticket=888)),
                    ("deals", -3, dict(time_msc=T0 + DAY + 1)),
                    ("history", -1, dict(time_done_msc=T0 + 9 * DAY - 1)),
                    ("history", -1, dict(time_setup_msc=T0 + 1)),
                    ("history", -1, dict(time_setup_msc=T0 + DAY + 1)),
                    ("history", -1, dict(position_id=888))):
                image = json.loads(valid)
                if change is None:
                    image[kind].pop(index)
                else:
                    image[kind][index].update(change)
                book.write_text(json.dumps(image), encoding="utf-8")
                rejected = child(root, "recover", **opts)[-1]
                check(rejected[0] in ("partial", "conflict") and rejected[4:7] == partial[4:7],
                      closing, change, rejected)
                child(root, "next:10000000" if closing else "close:2:30000000", **opts)
                audit(root, 2 if closing else 1)
                check(evidence() == committed, "invalid history changed durable state", change)
            book.write_bytes(valid)
            final = child(root, "recover", "reverse", **opts)[-1]
            check(final[0] == ("closed" if closing else "filled"), final)
            audit(root, 2 if closing else 1)


def expired_close(root, command, opts):
    """A local deadline after dispatching is neither a rejection nor permission to retry."""
    requests = audit(root, 2)
    check([request["action"] for request in requests] == [1, 8], requests)
    for action, hook in ((command, "expire-after-barrier"), ("recover", 0),
                         (command, 0), ("recover", 0)):
        rows = child(root, action, revision=hook, **opts)
        for row in rows:
            check(row == ["reconciling", "7", "3", "20000000", "0", "20000000", "0", "0", "1"], row)
        check(audit(root, 2) == requests, action)
    trace = Path(root, "dispatch.log").read_text(encoding="utf-8")
    print(trace, flush=True)
    before, marker, after = trace.partition("after durable dispatching delay_ms=")
    check(marker and "op=3" in before and "barrier=1 result=0" in before.split("op=3")[-1], trace)
    check(before.count("fake order_send entered") == 2 and "fake order_send entered" not in after
          and "result=1" not in after and after.count("dispatch admission=") == 1, trace)
    timing = re.search(r"admission=account_ok snapshot_ms=(\d+) tick_ms=\d+ "
                       r"account_matches=\d+/\d+ transport=deadline snapshot_ms=(\d+)", after)
    check(timing and int(timing[1]) <= 1000 < int(timing[2]), trace)


def cancel(mode, deviation, closing=False, scenario="ok", revision=0, expire=False):
    """Cancel only the broker-bound remainder. Restart between both terminal CASes."""
    opts = dict(mode=mode, deviation=deviation, filling=2, at=T0)
    with execution_case() as root:
        if closing:
            check(child(root, "nano:30000000", **opts)[-1][0] == "filled")
        action = "close:2:30000000" if closing else "nano:30000000"
        row = child(root, action, "return-partial", **opts)[-1]
        check(row[0] == "partial", row)
        op = 3 if closing else 2
        opts["at"] = T0 + 3 * DAY
        command = f"cancel:{op}"
        crash = bool(revision) or scenario in ("entered", "lost-remove")
        result = child(root, command, scenario, revision=revision, crash=crash, **opts)
        calls = op - 1 if revision and revision <= 8 else op
        requests = audit(root, calls)
        if calls == op:
            check(requests[-1] == dict(action=8, order=7020 if closing else 7010), requests)
        replay = child(root, "recover", **opts)[-1]
        duplicate = child(root, command, **opts)[-1]
        audit(root, calls)
        if scenario in ("remove-pending", "none", "entered", "reject") or (revision and revision <= 8):
            expected = "rejected" if scenario == "reject" else (
                "blocked" if revision and revision <= 6 else "reconciling")
            check(replay[0] == expected, replay)
            if scenario == "reject":
                check(replay[5:8] == ["20000000" if closing else "10000000", "20000000", "10006"], replay)
            check(duplicate[0] not in ("filled", "closed", "cancelled"), duplicate)
            return
        if result:
            check(result[-1][0] == "cancelled", result)
        amount = 10000000 if closing == (scenario == "racing-fill") else 20000000
        check(replay[0] == "cancelled" and replay[5:7] == [str(amount), "0"], replay)
        check(duplicate[:7] == replay[:7], duplicate)
        close = f"close:{op + 1}:{amount}"
        if expire:
            return expired_close(root, close, opts)
        final = child(root, close, **opts)[-1]
        check(final[0] == "closed", final)
        check(child(root, "recover", **opts)[-1][0] == "closed")
        audit(root, op + 1)


def continuing_return(scenario, revision=0):
    """A refused or unresolved REMOVE cannot hide executions of the original RETURN."""
    rejected = scenario == "reject"
    blocked = scenario in ("slow-admission", "wrong-order") or 0 < revision <= 6
    status = "blocked" if blocked else "rejected" if rejected else "reconciling"
    code = "10006" if rejected else "10009" if scenario == "remove-pending" else "0"
    for closing in (False, True):
        opts = dict(mode=3, filling=2, at=T0)
        with execution_case() as root:
            if closing:
                child(root, "nano:30000000", **opts)
            parent = "close:2:30000000" if closing else "nano:30000000"
            check(child(root, parent, "return-partial", **opts)[-1][0] == "partial")
            op = 3 if closing else 2
            cancel_cmd = f"cancel:{op}"
            calls = op - 1 if blocked or revision else op
            mutation = "wrong-order" if scenario == "wrong-order" else ""
            opts["at"] = T0 + 2 * DAY
            child(root, cancel_cmd, "ok" if mutation else scenario, mutation=mutation,
                  revision=revision, crash=bool(revision), **opts)
            removed = child(root, "recover", **opts)[-1]
            check(removed[0] == status and removed[6:] == [
                "20000000", code, "0" if blocked else "1"], removed)
            for days, pending in ((5, 10000000), (32, 0)):
                opts["at"] = T0 + days * DAY
                row = child(root, "recover", "late-return", **opts)[-1]
                remaining = pending if closing else 30000000 - pending
                check(row[:3] == [status, "7", str(op)] and
                      row[5:8] == [str(remaining), str(pending), code], row)
                check(child(root, cancel_cmd, **opts)[-1] == row)
                if pending or not rejected:
                    check(child(root, f"close:{op + 1}:10000000", **opts)[0][0] == "blocked")
                audit(root, calls)
            if not rejected:
                check(child(root, "next:10000000", **opts)[0][0] == "blocked")
                audit(root, calls)
                continue
            if not closing:
                check(child(root, "close:3:30000000", **opts)[-1][0] == "closed")
            check(child(root, "next:10000000", **opts)[-1][0] == "filled")
            check(child(root, "recover", **opts)[-1][:3] == ["filled", "8", "1"])
            audit(root, 4)


def interrupted_removals():
    for revision in range(1, 9):
        continuing_return("ok", revision)
    for scenario in ("slow-admission", "wrong-order"):
        continuing_return(scenario)


def cancellation_matrix():
    cancel(3, "-", scenario="racing-fill", expire=True)
    for scenario in ("reject", "remove-pending", "none"):
        continuing_return(scenario)
    for mode, deviation in ((1, 7), (0, 0), (3, "-")):
        for closing in (False, True):
            for scenario in ("ok", "racing-fill"):
                cancel(mode, deviation, closing, scenario)
    for scenario in ("lost-remove", "entered", "none", "reject", "remove-pending"):
        cancel(3, "-", scenario=scenario)
    cancel(3, "-", closing=True, scenario="reject")
    for revision in (1, 7, 8, 9, 12, 13):
        cancel(3, "-", scenario="racing-fill", revision=revision)
    opts = dict(mode=3, filling=2)
    for mutation in ("wrong-order", "wrong-rest", "lease", "ticket", "denied", "account"):
        with execution_case() as root:
            check(child(root, "nano:30000000", "return-partial", **opts)[-1][0] == "partial")
            refused = child(root, "cancel:2", mutation=mutation, **opts)[0]
            check(refused[0] in ("blocked", "conflict") and refused[-2:] == ["0", "0"], mutation, refused)
            audit(root, 1)


def execution(mode, deviation):
    """Audit the mapping at the broker and replay the same immutable identities."""
    for filling in (0, 1, 2):
        opts = dict(mode=mode, deviation=deviation, filling=filling)
        with execution_case() as root:
            row = child(root, "nano:30000000", **opts)[-1]
            check(row[:6] == ["filled", "7", "1", "30000000", "30000000", "30000000"], row)
            check(child(root, "nano:20000000", **opts)[0][0] == "conflict")
            check(child(root, "next:10000000", **opts)[0][0] == "blocked")
            check(child(root, "close:2:30000000", **opts)[-1][0] == "closed")
            check(child(root, "recover", **opts)[-1][0] == "closed")
            opened, closed = audit(root, 2)
            expected = dict(action=1, type=0, type_filling=filling, volume=0.03,
                            symbol="EURUSD", price=1.2)
            if deviation != "-":
                expected["deviation"] = deviation
            check(opened == expected, opened)
            check(closed == dict(expected, type=1, price=1.19, position=7110), closed)
    for mutation in ("wrong-symbol", "future", "stale", "crossed", "price", "nan",
                     "missing-tick", "market"):
        with execution_case() as root:
            row = child(root, "sell:30000000", mutation=mutation, **opts)[0]
            check(row[0] == "blocked" and row[-1] == "0", mutation, row)
            audit(root, 0)
    for scenario, code in (("requote", "10004"), ("reject", "10006"), ("none", "0")):
        with execution_case() as root:
            row = child(root, "nano:30000000", scenario, **opts)[0]
            check(row[0] == ("reconciling" if code == "0" else "rejected") and row[-2] == code, row)
            replay = child(root, "nano:30000000", **opts)[0]
            check(replay[0] == row[0] and replay[-2] == code, row, replay)
            audit(root, 1)
    for malformed in ("wrong-echo", "bool-ticket", "rejection-with-fill"):
        with execution_case() as root:
            row = child(root, "nano:30000000", malformed, **opts)[0]
            check(row[0] == "reconciling" and row[-2] == "0", malformed, row)
            check(child(root, "recover", **opts)[-1][0] == "reconciling")
            audit(root, 1)


if __name__ == "__main__":
    if sys.argv[3:] == ["disputed-zero"]:
        disputed_zero()
        sys.exit(0)
    if sys.argv[3:] == ["account-replay"]:
        account_replay()
        account_controls()
        account_interruptions()
        sys.exit(0)
    if sys.argv[3:] == ["order-first"]:
        order_first()
        sys.exit(0)
    if sys.argv[3:] == ["cancel"]:
        cancellation_matrix()
        sys.exit(0)
    if sys.argv[3:] == ["execution"]:
        delayed_probes()
        transport_boundaries()
        minimum_remainder()
        directional_permissions()
        execution(1, 7)
        execution(0, 0)
        execution(3, "-")
        for mode, deviation in ((1, 7), (0, 0), (3, "-")):
            returned(mode, deviation)
        sys.exit(0)
    if sys.argv[3:] == ["interrupted-removals"]:
        interrupted_removals()
        sys.exit(0)
    if sys.argv[3:] in (["evidence"], ["evidence-core"]):
        late_evidence()
        if sys.argv[3] == "evidence":
            interrupted_removals()
        receipt_echo()
        journal_formats()
        publication_interruptions()
        incomplete_evidence()
        sys.exit(0)
    round_trip()
    close_failures()
    missing_evidence()
    market()
    interruptions()
    quantities()
