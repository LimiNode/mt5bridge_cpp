"""Windows ABI 8 load profile. Only the in-process synthetic source is used."""
import ctypes as c
import json
import statistics
import time
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from tests import test_fake_mt5_runtime as rt


def working_set():
    """Peak resident bytes (process lifetime, including Python and NumPy)."""
    fields = c.c_size_t * 10
    memory = fields()
    process = c.c_void_p(-1)
    if not c.windll.psapi.GetProcessMemoryInfo(process, c.byref(memory), c.sizeof(memory)):
        raise c.WinError()
    return int(memory[1])


def profile(n, batch, slow):
    dll = rt.FakeMt5RuntimeTests.module
    fake = rt.fake_module([])
    symbols = [f"TEST{i:02}" for i in range(n)]
    calls = dict.fromkeys(symbols, 0)
    origins = {}
    sent = {}
    latency = []
    arrivals = [[] for _ in symbols]
    seen = [set() for _ in symbols]
    gaps = []
    duplicates = []
    sources = (rt.Mt5TickSourceRequest * n)(
        *(rt.Mt5TickSourceRequest(s.encode(), 0, 0) for s in symbols))
    req = rt.Mt5SubscriptionRequest(sources, n, 20, batch, 2 if slow else 256, 0, 0, (0, 0))
    handle = rt.Mt5SubscriptionHandle()

    def fetch(symbol, when, count, flags):
        lower = round(when.timestamp() * 1000)
        origin = origins.setdefault(symbol, lower)
        calls[symbol] += 1
        if symbol == symbols[0] and calls[symbol] == 1:
            time.sleep(.075)
        # One burst per forward pass, all timestamps tied, stable tail.
        size = min(96, ((calls[symbol] + 1) // 2 - 1) * 4)
        stamp = time.perf_counter_ns()
        for i in range(max(0, size - 4), size):
            sent.setdefault((symbol, i), stamp)
        return rt.page(origin, size if lower <= origin else 0)[:count]

    @rt.FakeMt5RuntimeTests.event_callback_type
    def collect(event, _):
        data = event.contents
        i = data.source_index
        if data.type == rt.MT5_SUBSCRIPTION_GAP:
            gaps.append((i, data.gap_reason, data.dropped))
        if data.type == rt.MT5_SUBSCRIPTION_TICK_BATCH:
            stamp = time.perf_counter_ns()
            arrivals[i].append(stamp)
            ticks = c.cast(data.ticks, c.POINTER(rt.Mt5Tick))
            for j in range(data.count):
                ticket = ticks[j].volume
                if ticket in seen[i]:
                    duplicates.append((i, ticket))
                seen[i].add(ticket)
                latency.append((stamp - sent[symbols[i], ticket]) / 1e6)
        return 0

    def checked(status):
        if status < 0:
            raise RuntimeError("realtime ABI failure")

    sys.modules["MetaTrader5"] = fake
    fake.copy_ticks_from = fetch
    checked(dll.mt5bridge_initialize(None))
    try:
        start = time.perf_counter_ns()
        checked(dll.mt5bridge_subscribe_ticks(c.byref(req), c.byref(handle)))
        while min(calls.values()) < 54:
            if time.perf_counter_ns() - start > 10_000_000_000:
                raise TimeoutError(calls)
            time.sleep(.075 if slow else .001)
            checked(dll.mt5bridge_process_events(4096, collect, None))
        checked(dll.mt5bridge_process_events(4096, collect, None))
        checked(dll.mt5bridge_unsubscribe(handle))
    finally:
        dll.mt5bridge_shutdown()
        sys.modules.pop("MetaTrader5")
    missing = n * 96 - sum(map(len, seen))
    dropped = sum(g[2] for g in gaps)
    if duplicates or (not slow and gaps) or missing != dropped * min(4, batch):
        raise AssertionError((calls, duplicates, missing, gaps))
    pauses = [round(max(b - a for a, b in zip([start] + t, t)) / 1e6, 2)
              for t in arrivals]
    print(json.dumps(dict(sources=n, batch=batch, slow=slow, python_calls=sum(calls.values()),
                          peak_process_mib=round(working_set() / 2**20, 1),
                          p50_ms=round(statistics.median(latency), 2),
                          p95_ms=round(statistics.quantiles(latency, n=20)[18], 2),
                          max_pause_ms=pauses, dropped_batches=dropped, lost_ticks=missing,
                          gaps=len(gaps), duplicates=len(duplicates))), flush=True)


if __name__ == "__main__":
    rt.FakeMt5RuntimeTests.setUpClass()
    for source_count in (2, 8, 32):
        for size in (1, 1024):
            for stalled in (False, True):
                profile(source_count, size, stalled)
