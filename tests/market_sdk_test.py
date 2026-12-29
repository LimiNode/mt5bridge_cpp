"""Build a standalone C++17 consumer of the installed package and embedded fake."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def installed(build, config, home, generator, platform=""):
    tests = Path(__file__).resolve().parent
    if not (tests / "fake_market_mt5_module" / "MetaTrader5.py").is_file():
        raise RuntimeError("market fixture missing")
    with tempfile.TemporaryDirectory(dir=Path(build).resolve()) as temp:
        root = Path(temp)
        prefix, out = root / "install", root / "build"
        subprocess.run(["cmake", "--install", build, "--config", config, "--prefix", prefix],
                       check=True)
        architecture = ["-A", platform] if platform else []
        subprocess.run(["cmake", "-S", tests / "installed_market", "-B", out, "-G", generator,
                        *architecture, f"-DCMAKE_PREFIX_PATH={prefix}", f"-DCMAKE_BUILD_TYPE={config}"],
                       check=True)
        subprocess.run(["cmake", "--build", out, "--config", config, "--parallel", "3"], check=True)
        dll = prefix / "bin" / "mt5_bridge.dll"
        subprocess.run(["cmake", "-E", "copy_if_different", Path(home, "python311.dll"),
                        dll.parent], check=True)
        env = dict(os.environ, PYTHONHOME=str(home),
                   PYTHONPATH=str(tests / "fake_market_mt5_module"), PYTHONDONTWRITEBYTECODE="1",
                   MT5BRIDGE_FAKE_SESSION=temp)
        bars, = out.rglob("terminal_bars_test.exe")
        for phase in ("first", "restart"):
            subprocess.run([bars, dll, root, phase], cwd=temp, env=env, check=True, timeout=30)
        bounds, = out.rglob("tick_continuity_test.exe")
        subprocess.run([bounds, dll], cwd=temp, env=env, check=True, timeout=30)
        for name in ("market_feed_test", "multisymbol_watch", "pair_signal", "recover_ticks"):
            exe, = out.rglob(name + ".exe")
            args = [exe, dll] if name == "market_feed_test" else [exe, dll, root]
            subprocess.run(args, cwd=temp, env=env, check=True, timeout=30)
            if name != "market_feed_test":
                if name == "recover_ticks":
                    subprocess.run(args, cwd=temp, env=env, check=True, timeout=30)
                missing = env.copy()
                missing.pop("MT5BRIDGE_FAKE_SESSION")
                negative = subprocess.run(args, cwd=temp, env=missing, timeout=10,
                                          capture_output=True)
                if negative.returncode != 1 or b"isolated fake root" not in negative.stderr:
                    raise AssertionError((name, "missing fake guard"))


if __name__ == "__main__":
    installed(*sys.argv[1:])
