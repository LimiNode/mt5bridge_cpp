"""Black-box qualification of a C++17 application linked only to the installed SDK."""

import json
import os
from pathlib import Path
import platform
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import time


FAKE = Path(__file__).parent / "fake_manager_mt5_module"


def environment(home, root, scenario):
    env = dict(os.environ, PYTHONHOME=str(home), PYTHONPATH=str(FAKE.resolve()),
               PYTHONDONTWRITEBYTECODE="1", MT5BRIDGE_FAKE_SESSION=str(root),
               MT5BRIDGE_FAKE_SCENARIO=scenario,
               MT5BRIDGE_FAKE_MODE="3" if scenario in (
                   "refused-remove", "uncertain-remove", "blocked-remove", "return-partial",
                   "aged-return") else "2")
    env.pop("MT5BRIDGE_FAKE_EVENT_MSC", None)
    env.pop("MT5BRIDGE_TEST_FAIL_AFTER_COMMAND", None)
    if scenario == "worker-error":
        env["MT5BRIDGE_TEST_FAIL_AFTER_COMMAND"] = "1"
    if scenario in ("late-zero", "retry-marker"):
        env["MT5BRIDGE_TRACE_EXECUTION"] = "1"
    env["PATH"] = os.pathsep.join((str(home), env["PATH"]))
    return env


def child(exe, dll, home, root, command, scenario="ok", expect=0):
    env = environment(home, root, scenario)
    result = subprocess.run([exe, dll, root, command], env=env, timeout=30,
                            capture_output=True, text=True, errors="replace")
    print(command, result.stdout, result.stderr, flush=True)
    if result.returncode != expect:
        raise AssertionError((command, result.returncode, result.stdout, result.stderr))
    if scenario in ("late-zero", "retry-marker") and "fake order_send entered" in result.stderr:
        raise AssertionError("unexpected transport entry")
    return result.stdout.splitlines()


def sequential(bot, dll, home, size, samples=1):
    """Populate only via V1; count independent broker entries and measure cold process replay."""
    # Use a private path on the build volume, retaining its exact journal binding on failure.
    root = Path(tempfile.mkdtemp(prefix="bot-failure-", dir=Path.cwd()))
    trace = root / "trace.log"
    trace.write_text(f"seed=deterministic root={root} scenario=sequential size={size} "
                     f"system={platform.platform()} python={sys.version} dll={dll}\n", encoding="utf-8")

    def run(action):
        env = environment(home, root, "sequential")
        env["MT5BRIDGE_TRACE_EXECUTION"] = "1"
        started = time.monotonic_ns()
        with trace.open("a", encoding="utf-8") as log:
            print(action, started, file=log, flush=True)
            try:
                # Only population may take hours. Each cold start gets its own limit.
                budget = (600 if action == "inspect" else 28800) if size == 100 else 120
                result = subprocess.run([bot, dll, root, action], env=env, timeout=budget,
                                        capture_output=True, text=True, errors="replace")
            except subprocess.TimeoutExpired as error:
                print(time.monotonic_ns(), "timeout", error.stdout, error.stderr, file=log)
                raise
            print(time.monotonic_ns(), result.returncode, result.stdout, result.stderr, file=log)
        if result.returncode:
            raise AssertionError((action, result.returncode, result.stdout[-500:], result.stderr[-500:]))
        if action == "inspect" and "fake order_send entered" in result.stderr:
            raise AssertionError("startup sent an order")
        return result.stdout

    try:
        print("journal", root / "journal", "deterministic", size, flush=True)
        population = run(str(size))
        waits = [int(value) for value in re.findall(r" wait_ms=(\d+) ", population)]
        if len(waits) != 2 * size:
            raise AssertionError(("missing command timings", size, waits))
        expected = []
        for n in range(size):
            symbol = "GBPUSD" if n % 2 else "EURUSD"
            deal = dict(action=1, type=n % 2, symbol=symbol, volume=0.03, type_filling=1)
            expected += [deal, dict(deal, type=1 - n % 2, position=7110 + 20 * n)]
        book = json.loads((root / "broker.json").read_text())
        if (book["orders"] or book["positions"] or book["requests"] != expected or
                len(book["history"]) != len(expected) or len(book["deals"]) != len(expected)):
            raise AssertionError(("unexpected broker state", book))
        journal = root / "journal"
        total = sum(p.stat().st_size for p in journal.rglob("*") if p.is_file())
        def inspect():
            rows = run("inspect")
            match = re.fullmatch(rf"startup_us=(\d+) trade={size} operation=2 status=CLOSED open=0 pending=0\s*", rows)
            if not match:
                raise AssertionError(rows)
            return int(match[1])

        measurements = []
        reads = []
        for _ in range(samples):
            measurements.append(inspect())
            reads.append(int((root / "reads.txt").read_text()))
        if size == 10:
            # Ticket relationships, not the last row of either array, own replay.
            if json.loads((root / "broker.json").read_text()) != book:
                raise AssertionError("startup changed broker state")
            book["history"].reverse()
            deals = book["deals"]
            book["deals"] = deals[1::2] + deals[::2]
            (root / "broker.json").write_text(json.dumps(book))
            inspect()
            print("reordered history and deals: CLOSED trade=10 open=0 pending=0", flush=True)
        calls = (root / "calls.txt").read_text().splitlines()
        if (calls != [str(i + 1) for i in range(len(expected))] or
                json.loads((root / "broker.json").read_text()) != book):
            raise AssertionError(("transport count after replay", calls))
        print("closed", size, "calls", len(calls), "journal_bytes", total,
              "deal_reads", reads, "startup_us", measurements,
              "median_us", statistics.median(measurements), "max_wait_ms", max(waits), flush=True)
    except Exception:
        print("preserved", root, file=sys.stderr)
        raise
    shutil.rmtree(root)


def bot_cases(bot, dll, home):
    """Stop on uncertain completion, reject a second pair, verify partial reduction and split deals."""
    sequential(bot, dll, home, 10)
    runner = bot.with_name("managed_sdk_lifecycle.exe")
    with tempfile.TemporaryDirectory() as root:
        for action, count in (("two-pairs", 3), ("two-pairs-restart", 4)):
            child(runner, dll, home, root, action, "sequential")
            book = json.loads(Path(root, "broker.json").read_text())
            if (len(book["requests"]) != count or len(Path(root, "calls.txt").read_text().splitlines()) != count or
                    len(book["positions"]) != 4 - count or book["orders"]):
                raise AssertionError((action, book))
    for action, scenario, status, calls in (("partial", "ok", "CLOSED", 3),
                                            ("1", "split", "CLOSED", 2),
                                            ("1", "none", "RECONCILING", 1),
                                            ("1", "placed", "RECONCILING", 1),
                                            ("1", "closed", "REJECTED", 1)):
        with tempfile.TemporaryDirectory() as root:
            child(bot, dll, home, root, action, scenario, expect=int(status != "CLOSED"))
            before = json.loads(Path(root, "broker.json").read_text())
            rows = child(bot, dll, home, root, "inspect")
            if (f"status={status} " not in rows[0] or len(before["requests"]) != calls or
                    len(Path(root, "calls.txt").read_text().splitlines()) != calls or
                    before != json.loads(Path(root, "broker.json").read_text())):
                raise AssertionError((scenario, rows, before))
            if scenario == "split" and [d["volume"] for d in before["deals"]] != [0.01, 0.02] * 2:
                raise AssertionError(before)
            if action == "partial" and [r["volume"] for r in before["requests"]] != [0.03, 0.01, 0.02]:
                raise AssertionError(before)
    with tempfile.TemporaryDirectory() as root:
        env = environment(home, root, "sequential")
        env.pop("MT5BRIDGE_FAKE_SESSION")
        stopped = subprocess.run([bot, dll, root, "10"], capture_output=True, env=env, timeout=10)
        if stopped.returncode != 1 or b"isolated fake root" not in stopped.stderr or any(Path(root).iterdir()):
            raise AssertionError("unverified fixture admitted")
        env["MT5BRIDGE_FAKE_SESSION"] = root
        env["PYTHONPATH"] = str(FAKE.resolve().parent / "fake_market_mt5_module")
        other = subprocess.run([bot, dll, root, "10"], capture_output=True, env=env, timeout=10)
        if other.returncode != 1 or b"fake session not confirmed" not in other.stderr or Path(root, "journal").exists():
            raise AssertionError("wrong fixture admitted")


def example(exe, dll, home):
    with tempfile.TemporaryDirectory() as root:
        for command, expected, calls in (
                ("open", "7 1 9 30000000 30000000 0 10009", 1),
                ("reduce", "7 2 9 10000000 20000000 0 10009", 2),
                ("recover", "7 2 9 10000000 20000000 0 10009", 2),
                ("reduce", "7 2 9 10000000 20000000 0 10009", 2),
                ("finish", "7 3 11 20000000 0 0 10009", 3),
                ("recover", "7 3 11 20000000 0 0 10009", 3),
                ("next", "8 1 9 10000000 10000000 0 10009", 4)):
            rows = child(exe, dll, home, root, command)
            events = [row for row in rows if row.startswith("event ")]
            if not events or rows[-1] != "result " + expected:
                raise AssertionError((expected, rows))
            label = "CLOSED" if expected.split()[2] == "11" else "FILLED"
            if rows[-2] != f"command handled: {label}; retained trade: {label}; needs observation: no":
                raise AssertionError(("command/trade presentation", rows))
            book = json.loads(Path(root, "broker.json").read_text())
            if len(book["requests"]) != calls or len(Path(root, "calls.txt").read_text().splitlines()) != calls:
                raise AssertionError((command, book))
            if command == "open" and not events[-1].endswith("order=7010 deal=7011 position=7010 ticket=7110"):
                raise AssertionError(events)


def changed_position_ticket(exe, dll, home):
    """A broker can reticket a position without changing its historical identifier."""
    with tempfile.TemporaryDirectory() as root:
        child(exe, dll, home, root, "open")
        path = Path(root, "broker.json")
        book = json.loads(path.read_text())
        position, = book["positions"]
        if (position["identifier"], position["ticket"]) != (7010, 7110):
            raise AssertionError(position)
        position["ticket"] = 8110
        path.write_text(json.dumps(book))
        for action in ("recover", "reduce", "recover"):
            rows = child(exe, dll, home, root, action)
            if not any(row.endswith(" position=7010 ticket=8110") for row in rows):
                raise AssertionError(("stale position ticket", rows))
        child(exe, dll, home, root, "finish")
        final = json.loads(path.read_text())
        if (final["positions"] or final["orders"] or
                [r.get("position") for r in final["requests"]] != [None, 8110, 8110] or
                [d["position_id"] for d in final["deals"]] != [7010] * 3 or
                Path(root, "calls.txt").read_text().splitlines() != ["1", "2", "3"]):
            raise AssertionError(final)


def worker_recovery(runner, dll, home, block_history):
    """Keep the same worker through a failed write, then dispute its zero on restart."""
    with tempfile.TemporaryDirectory() as root:
        journal = Path(root, "journal")
        path = Path(root, "broker.json")
        for action in ("placed", "placed-next"):
            previous = set(journal.glob("op-*.bin"))
            child(runner, dll, home, root, action, "placed")
            book = json.loads(path.read_text())
            order = book["orders"].pop()
            book["history"].append(dict(order, state=2, time_done_msc=order["time_setup_msc"]))
            path.write_text(json.dumps(book))
        waiting, = set(journal.glob("op-*.bin")) - previous
        initial = waiting.read_bytes()
        historical, = previous
        obstruction = (historical if block_history else waiting).with_suffix(".bin.tmp")
        obstruction.mkdir()
        Path(root, "obstruction").write_text(obstruction.name)
        child(runner, dll, home, root, "retry-marker", "retry-marker")
        reads = Path(root, "reads.jsonl")
        if reads.read_text().splitlines() != ["[]", "[]"] or waiting.read_bytes() == initial:
            raise AssertionError("worker skipped replay or settlement")
        deal = dict(ticket=7021, order=7020, position_id=7020, type=0, symbol="EURUSD",
                    magic=0, entry=0, reason=0, volume=0.03, price=1.2, profit=0.0, commission=0.0,
                    swap=0.0, fee=0.0, time_msc=order["time_setup_msc"], comment="")
        Path(root, "late.json").write_text(json.dumps(dict(deal=deal, read=1)))
        child(runner, dll, home, root, "late-zero", "late-zero")
        child(runner, dll, home, root, "late-zero")
        if (reads.read_text().splitlines() != ["[]", "[]", "[7021]"] or
                json.loads(path.read_text()) != book or
                Path(root, "calls.txt").read_text().splitlines() != ["1", "2"]):
            raise AssertionError("worker lost a late conflict or repeated dispatch")


def lifecycle(exe, dll, home, testing=True):
    runner = Path(exe).with_name("managed_sdk_lifecycle.exe")
    for block_history in (False, True):
        worker_recovery(runner, dll, home, block_history)
    for scenario, label in (("closed", "REJECTED"), ("closed-short", "RECONCILING")):
        with tempfile.TemporaryDirectory() as root:
            for broker in (scenario, "ok"):
                rows = child(exe, dll, home, root, "open", broker, expect=2)
                pending = "yes" if label == "RECONCILING" else "no"
                if rows[-2] != f"command handled: {label}; retained trade: {label}; needs observation: {pending}":
                    raise AssertionError(("command completion mistaken for execution", rows))
            if Path(root, "calls.txt").read_text().splitlines() != ["1"]:
                raise AssertionError("typed example retried an unresolved or refused OPEN")
    with tempfile.TemporaryDirectory() as root:
        for action in ("placed", "first-execution"):
            child(runner, dll, home, root, action, action)
        if Path(root, "calls.txt").read_text().splitlines() != ["1"]:
            raise AssertionError("order-first recovery repeated a request")
    for scenario in ("vanish-cancel", "vanish-expire"):
        for previous in (False, True):
            with tempfile.TemporaryDirectory() as root:
                child(runner, dll, home, root, "placed", "placed")
                if previous:
                    path = Path(root, "broker.json")
                    book = json.loads(path.read_text())
                    order = book["orders"].pop()
                    book["history"].append(dict(order, state=2, time_done_msc=order["time_setup_msc"]))
                    path.write_text(json.dumps(book))
                    child(runner, dll, home, root, "placed-next", "placed")
                action = "vanished-next" if previous else "vanished"
                child(runner, dll, home, root, action, scenario)
                child(runner, dll, home, root, action)
                expected = ["1", "2"] if previous else ["1"]
                if (Path(root, "calls.txt").read_text().splitlines() != expected or
                        len(list(Path(root, "journal").glob("op-*.bin"))) != len(expected)):
                    raise AssertionError("contradiction admitted another operation")
    if testing:  # Requires the test-only worker fault hook, absent from production.
        with tempfile.TemporaryDirectory() as root:
            child(runner, dll, home, root, "worker-error", "worker-error")
            rows = child(exe, dll, home, root, "open")
            if (rows[-1] != "result 7 1 9 30000000 30000000 0 10009" or
                    Path(root, "calls.txt").read_text().splitlines() != ["1"]):
                raise AssertionError(("worker failure replay", rows))
    for action in ("replace", "shutdown-error"):
        with tempfile.TemporaryDirectory() as root:
            child(runner, dll, home, root, action, action)
    for scenario in ("closed", "closed-short", "closed-with-deal"):
        with tempfile.TemporaryDirectory() as root:
            action = "rejected" if scenario == "closed" else "uncertain"
            child(runner, dll, home, root, action, scenario)
            # A second process can now trade, but must recover the original outcome.
            child(runner, dll, home, root, "restart-" + action, "ok")
            book = json.loads(Path(root, "broker.json").read_text())
            if (Path(root, "calls.txt").read_text().splitlines() != ["1"] or
                    book != dict(requests=[dict(action=1, type=0, type_filling=1,
                                                symbol="EURUSD", volume=0.03)],
                                 positions=[], orders=[], history=[], deals=[])):
                raise AssertionError((scenario, book))
    for action in ("stop", "destroy", "shutdown", "events", "late", "reinitialize", "stop-race"):
        with tempfile.TemporaryDirectory() as root:
            if action == "late":
                child(runner, dll, home, root, "late-start", "late-signal")
            scenario = {"late": "late-signal", "events": "ok", "reinitialize": "reinitialize",
                        "stop-race": "stop-race"}.get(action, "slow")
            child(runner, dll, home, root, action, scenario)
            rows = child(exe, dll, home, root, "recover")
            if rows[-1] != "result 7 1 9 30000000 30000000 0 10009":
                raise AssertionError((action, rows))
            if Path(root, "calls.txt").read_text().splitlines() != ["1"]:
                raise AssertionError("repeated send after stop or replay")
    for action in ("refused-remove", "uncertain-remove", "blocked-remove"):
        with tempfile.TemporaryDirectory() as root:
            child(runner, dll, home, root, action, action)
            expected = ["1"] if action == "blocked-remove" else ["1", "2"]
            if Path(root, "calls.txt").read_text().splitlines() != expected:
                raise AssertionError("observation repeated a broker command")
    with tempfile.TemporaryDirectory() as root:
        child(runner, dll, home, root, "after-remove", "return-partial")
        child(runner, dll, home, root, "after-reject", "reject")
        child(runner, dll, home, root, "after-close")
        if Path(root, "calls.txt").read_text().splitlines() != ["1", "2", "3", "4"]:
            raise AssertionError("a refused or duplicate command entered the transport")
    for scenario in ("real", "contest", "account"):
        with tempfile.TemporaryDirectory() as root:
            child(runner, dll, home, root, "refuse", scenario)
            if Path(root, "calls.txt").exists():
                raise AssertionError("unpinned or non-demo session sent")
    with tempfile.TemporaryDirectory() as root:
        holder = subprocess.Popen([runner, dll, root, "holder"], env=environment(home, root, "ok"),
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            deadline = time.monotonic() + 15
            while not Path(root, "held").exists():
                if holder.poll() is not None or time.monotonic() > deadline:
                    raise AssertionError("holder could not acquire shared directory")
                time.sleep(0.02)
            child(runner, dll, home, root, "refuse")
            if Path(root, "calls.txt").exists():
                raise AssertionError("contender sent")
        finally:
            Path(root, "release").touch()
            output = holder.communicate(timeout=20)
        if holder.returncode or Path(root, "calls.txt").read_text().splitlines() != ["1"]:
            raise AssertionError(output)


def demo_harness(dll, home):
    """Run the opt-in harness exclusively under the isolated fake module."""
    script = Path(__file__).resolve().parents[1] / "examples" / "managed_demo_smoke.py"
    confirm = "--confirm-one-demo-round-trip"

    def run(root, *flags, scenario="ok", expect=0, fault=None, target=0):
        journal = Path(root, "journal")
        journal.mkdir(exist_ok=True)
        command = [sys.executable, script, "--dll", Path(dll).resolve(), "--journal", journal,
                   "--server", "Manager-Demo", "--login", "424242", "--symbol", "EURUSD",
                   "--wait", "2", *flags]
        env = environment(home, root, scenario)
        env["MT5BRIDGE_FAKE_DEMO"] = "1"
        if fault is not None or not flags:
            command[1:2] = ["-I", "-B", Path(__file__).resolve().with_name("demo_gate_test.py")]
            env.pop("PYTHONPATH", None)
            env.update(MT5BRIDGE_DLL=str(Path(dll).resolve()), MT5BRIDGE_GATE_FAULT=fault or "",
                       MT5BRIDGE_GATE_DEAL=str(target), MT5BRIDGE_TRACE_EXECUTION="1")
        try:
            result = subprocess.run(command, env=env, cwd=root,
                                    capture_output=True, timeout=15, text=True, errors="replace")
        except subprocess.TimeoutExpired as exc:
            print("timeout", scenario, fault, flags, exc.stdout, exc.stderr, flush=True)
            raise
        print(scenario, fault, flags, result.stdout, result.stderr, flush=True)
        if result.returncode != expect:
            raise AssertionError((scenario, flags, result.stdout, result.stderr))
        return result.stdout.count("submitted V1"), result.stderr, result.stdout

    with tempfile.TemporaryDirectory() as root:
        run(root)
        if Path(root, "calls.txt").exists():
            raise AssertionError("inspection sent an order")
        run(root, confirm)
        run(root, "--observe")
        run(root, confirm, expect=1)
        book = json.loads(Path(root, "broker.json").read_text())
        if book["positions"] or book["orders"] or book["requests"] != [
                dict(action=1, type=0, type_filling=0, symbol="EURUSD", volume=0.01),
                dict(action=1, type=1, type_filling=0, symbol="EURUSD", volume=0.01, position=7110)]:
            raise AssertionError(book)
    for scenario in ("step", "price"):
        # A smaller increment does not change the actual minimum. No fixed quote is required.
        with tempfile.TemporaryDirectory() as root:
            if run(root, confirm, scenario=scenario)[0] != 2:
                raise AssertionError(("missing confirmed cycle", scenario))
    before_open = {"ahead": "future", "behind": "stale", "millilot": "actual minimum",
                   "unknown-time": "unknown time", "unmatched-head": "no new confirmed quote",
                   "head-error": "unconfirmed terminal head", "gap": "GAP",
                   "switched": "does not match"}
    after_open = {"lost-after": "source interrupted", "minimum-after": "actual minimum",
                  "gap-after": "GAP", "clock-after": "source time uncertain"}
    for scenario in ("real", "contest", "account", "denied", "quarter", "exposure", "none",
                     "missing-tick", "future", "stale", "crossed", "nan", "minimum",
                     *before_open, *after_open):
        with tempfile.TemporaryDirectory() as root:
            submitted, error, _ = run(root, confirm, scenario=scenario, expect=1)
            expected = int(scenario == "none" or scenario in after_open)
            if submitted != expected:
                raise AssertionError(("unexpected submit", scenario, submitted, error))
            if before_open.get(scenario, after_open.get(scenario, "")) not in error:
                raise AssertionError(("wrong rejection", scenario, error))
            if scenario in after_open or scenario in ("ahead", "millilot", "gap"):
                replay, _, state = run(root, "--observe", scenario=scenario)
                if replay or (scenario in after_open and "open=10000000 " not in state):
                    raise AssertionError(("unsafe observation", scenario, state))
            log = Path(root, "calls.txt")
            if (log.read_text().splitlines() if log.exists() else []) != ["1"] * expected:
                raise AssertionError(("unsafe smoke", scenario))

    faults = {"clock": "source time uncertain", "clock-recover": "source time uncertain",
              "delay": "source interrupted", "delay-recover": "source interrupted",
              "reset": "source interrupted", "shrink": "GAP", "within": "conflicting prices",
              "between": "conflicting prices", "volume": "", "later": ""}
    for target in (1, 2):
        for fault, reason in faults.items():
            with tempfile.TemporaryDirectory() as root:
                options = dict(scenario="gate", fault=fault, target=target)
                submitted, error, out = run(root, confirm, expect=int(bool(reason)), **options)
                expected = target - 1 if reason else 2
                if (reason not in error or submitted != expected or out.count("enter submit") != expected
                        or error.count("fake order_send entered") != expected
                        or f"inventory {target} {fault} positions {target - 1}" not in out):
                    raise AssertionError((target, fault, error, out))
                log = Path(root, "calls.txt")
                calls = [str(n + 1) for n in range(expected)]
                if (log.read_text().splitlines() if log.exists() else []) != calls:
                    raise AssertionError(("order_send", target, fault))
                replay, events, state = run(root, "--observe", **options)
                resulting = ("status=1 ", "status=9 ", "status=11 ")[expected]
                quantity = 10000000 if expected == 1 else 0
                if (replay or "fake order_send entered" in events
                        or resulting not in state or f"open={quantity} " not in state
                        or (log.read_text().splitlines() if log.exists() else []) != calls):
                    raise AssertionError(("unsafe restart", target, fault, state))
                print("gate", target, fault, "submit", submitted, "order_send", len(calls),
                      "observe", replay, resulting, flush=True)


def aged_return(seed, exe, dll, home):
    """Write an old journal in a separate process, then use only the installed V1 consumer."""
    with tempfile.TemporaryDirectory() as root:
        env = environment(home, root, "return-partial")
        env["MT5BRIDGE_FAKE_EVENT_MSC"] = "1700000000000"
        subprocess.run([seed, root, "nano:30000000", "0", "", "3", "2", "-",
                        env["MT5BRIDGE_FAKE_EVENT_MSC"]], env=env, check=True, timeout=15)
        runner = Path(exe).with_name("managed_sdk_lifecycle.exe")
        child(runner, dll, home, root, "aged-return", "aged-return")
        rows = child(exe, dll, home, root, "recover")
        if rows[-1] != "result 7 1 9 30000000 30000000 0 10010":
            raise AssertionError(rows)
        if Path(root, "calls.txt").read_text().splitlines() != ["1"]:
            raise AssertionError("late observation, refresh or restart sent another request")


def installed(build, config, home, generator, platform, seed=None):
    """Use the package export, not the source build tree or private targets."""
    with tempfile.TemporaryDirectory(dir=Path(build).resolve()) as root:
        prefix = Path(root, "sdk")
        consumer = Path(root, "app")
        project = Path(__file__).parent / "installed_manager"
        subprocess.run(["cmake", "--install", build, "--config", config, "--prefix", prefix], check=True)
        # Client restricts dependency search to safe locations, not %PATH%.
        subprocess.run(["cmake", "-E", "copy_if_different", Path(home, "python311.dll"),
                        prefix / "bin"], check=True)
        architecture = ["-A", platform] if platform else []
        subprocess.run(["cmake", "-S", project, "-B", consumer, "-G", generator, *architecture,
                        f"-DCMAKE_PREFIX_PATH={prefix}", f"-DCMAKE_BUILD_TYPE={config}"], check=True)
        subprocess.run(["cmake", "--build", consumer, "--config", config, "--parallel", "2"], check=True)
        exe, = consumer.rglob("managed_trade_example.exe")
        dll = prefix / "bin" / "mt5_bridge.dll"
        example(exe, dll, home)
        changed_position_ticket(exe, dll, home)
        if seed:
            aged_return(seed, exe, dll, home)
        lifecycle(exe, dll, home, testing=bool(seed))
        bot_cases(exe.with_name("sequential_bot.exe"), dll, home)
        demo_harness(dll, home)


if __name__ == "__main__":
    if sys.argv[1] == "--benchmark":
        for count in (1, 10, 100):
            sequential(*sys.argv[2:5], count, samples=5)
    elif sys.argv[1] == "--install":
        installed(*sys.argv[2:])
    else:
        example(*sys.argv[1:4])
        lifecycle(*sys.argv[1:4])
