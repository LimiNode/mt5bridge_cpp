"""Crash/restart qualification using ordinary commands in separate Windows processes."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


EXE, HOME_PATH = sys.argv[1:3]
FAKE_MODULE = Path(__file__).parent / "fake_manager_mt5_module"


def check(ok, *info):
    if not ok:
        raise AssertionError(info)


def child(root, action="open", scenario="ok", revision=0, mutation="", crash=False):
    env = dict(os.environ, PYTHONHOME=HOME_PATH, PYTHONPATH=str(FAKE_MODULE),
               MT5BRIDGE_FAKE_SESSION=root, MT5BRIDGE_FAKE_SCENARIO=scenario,
               MT5BRIDGE_MUTATION=mutation, PYTHONDONTWRITEBYTECODE="1")
    env["PATH"] = os.pathsep.join((HOME_PATH, env["PATH"]))
    result = subprocess.run([EXE, root, action, str(revision), mutation], env=env,
                            timeout=12, capture_output=True, text=True, errors="replace")
    check(result.returncode == (73 if crash else 0), action, scenario, revision,
          result.returncode, result.stdout, result.stderr)
    print(action, scenario, revision, mutation, result.stdout.strip(), flush=True)
    if crash:
        return None
    rows = result.stdout.splitlines()
    check(len(rows) == 2, rows, result.stderr)
    return [row.split() for row in rows]


def audit(root, calls):
    book = Path(root, "broker.json")
    log = Path(root, "calls.txt")
    requests = json.loads(book.read_text(encoding="utf-8"))["requests"] if book.exists() else []
    check(len(requests) == calls, requests, calls)
    check((len(log.read_text().splitlines()) if log.exists() else 0) == calls, calls)
    return requests


def market():
    with tempfile.TemporaryDirectory() as root:
        first, final = child(root)
        check(first[0] == "reconciling" and final[0:6] == ["filled", "7", "1", "1", "1", "1"],
              first, final)
        check(audit(root, 1) == [dict(action=1, type=0, type_filling=1,
                                     symbol="EURUSD", volume=1.0)])
        check(child(root, "recover")[-1][0] == "filled")
        check(child(root)[0][0] == "filled")
        audit(root, 1)
    for mutation in ("lease", "account", "denied", "filling", "step", "exposure"):
        with tempfile.TemporaryDirectory() as root:
            check(child(root, mutation=mutation)[0][0] == "blocked", mutation)
            check(child(root, "recover")[0][0] == "blocked")
            audit(root, 0)
    for scenario in ("reject", "none", "exception", "malformed", "late"):
        with tempfile.TemporaryDirectory() as root:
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
    with tempfile.TemporaryDirectory() as root:
        child(root, "before", crash=True)
        check(child(root, "recover")[-1][0] == "idle")
        audit(root, 0)
    with tempfile.TemporaryDirectory() as root:
        child(root, scenario="entered", crash=True)
        for action in ("recover", "open"):
            check(child(root, action)[-1][0] == "reconciling")
            audit(root, 1)
    # 1..6: create through rebase. 7..8: barrier/submitting. 9..12: result and settlement.
    for revision in range(1, 13):
        with tempfile.TemporaryDirectory() as root:
            child(root, revision=revision, crash=True)
            expected = "blocked" if revision <= 6 else "reconciling" if revision <= 8 else "filled"
            for action in ("recover", "open"):
                row = child(root, action)[-1]
                check(row[0] == expected, revision, row)
                check(int(row[-1]) == int(revision >= 7), row)
                audit(root, int(revision >= 9))


def quantities():
    for value in (1, 3, 5, 10, 25, 50):
        with tempfile.TemporaryDirectory() as root:
            units = str(value * 10_000_000)
            cmd = "nano:" + units
            scenario = "quarter" if value >= 25 else "ok"
            row = child(root, cmd, scenario)[-1]
            check(row[0] == "filled" and row[3:7] == [units, units, units, "0"], row)
            check(audit(root, 1)[0]["volume"] == value / 100)
            check(child(root, "recover", "step")[-1][3:7] == row[3:7])
    for units, scenario in ((0, "ok"), (15_000_000, "ok"), (10_000_000, "quarter"),
                            (2**64 - 1, "ok"), (101_000_000_000, "ok")):
        with tempfile.TemporaryDirectory() as root:
            check(child(root, f"nano:{units}", scenario)[0][0] == "invalid")
            audit(root, 0)
    for scenario in ("split", "first", "ioc", "invalid-deal", "overfill"):
        with tempfile.TemporaryDirectory() as root:
            initial = child(root, "nano:30000000", scenario)[-1]
            if scenario in ("invalid-deal", "overfill"):
                check(initial[0] == "reconciling" and initial[5] == "0", initial)
                continue
            if scenario == "ioc":
                check(initial[0] == "partial" and initial[3:7] ==
                      ["30000000", "10000000", "10000000", "0"], initial)
                check(child(root, "recover")[-1][3:7] == initial[3:7])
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


if __name__ == "__main__":
    market()
    interruptions()
    quantities()
