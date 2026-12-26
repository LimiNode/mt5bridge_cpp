"""Black-box qualification of a C++17 application linked only to the installed SDK."""

import json
import os
from pathlib import Path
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


def lifecycle(exe, dll, home):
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

    def run(root, *flags, scenario="ok", expect=0):
        journal = Path(root, "journal")
        journal.mkdir(exist_ok=True)
        command = [sys.executable, script, "--dll", Path(dll).resolve(), "--journal", journal,
                   "--server", "Manager-Demo", "--login", "424242", "--symbol", "EURUSD",
                   "--wait", "2", *flags]
        result = subprocess.run(command, env=environment(home, root, scenario),
                                capture_output=True, timeout=15, text=True, errors="replace")
        print(flags, result.stdout, result.stderr, flush=True)
        if result.returncode != expect:
            raise AssertionError((scenario, flags, result.stdout, result.stderr))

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
    for scenario in ("real", "contest", "account", "denied", "quarter", "exposure", "none"):
        with tempfile.TemporaryDirectory() as root:
            run(root, confirm, scenario=scenario, expect=1)
            log = Path(root, "calls.txt")
            if (log.read_text().splitlines() if log.exists() else []) != (["1"] if scenario == "none" else []):
                raise AssertionError(("unsafe smoke", scenario))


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
        if seed:
            aged_return(seed, exe, dll, home)
        lifecycle(exe, dll, home)
        demo_harness(dll, home)


if __name__ == "__main__":
    if sys.argv[1] == "--install":
        installed(*sys.argv[2:])
    else:
        example(*sys.argv[1:4])
        lifecycle(*sys.argv[1:4])
