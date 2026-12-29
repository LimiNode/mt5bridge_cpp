"""Control the terminal head independently from the visible host-time history."""
import ctypes as c
import sys
import time
import unittest

from tests import test_fake_mt5_runtime as rt


class ClockTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        rt.FakeMt5RuntimeTests.setUpClass()
        cls.dll = rt.FakeMt5RuntimeTests.module

    def test_age_clock_and_head_are_independent(self):
        names = "EMPTY QUIET MIXED AHEAD BEHIND IPC STALE SAME PRICE".split()
        fake = rt.fake_module([])
        since = {}
        heads = {}
        seen = [[] for _ in names]
        changed = False

        def fetch(symbol, when, count, flags):
            lower = round(when.timestamp() * 1000)
            start = since.setdefault(symbol, lower)
            now = time.time_ns() // 1_000_000
            if symbol == "IPC" and symbol not in heads:
                start = since[symbol] = now + 1
                time.sleep(.005)
            times = {"EMPTY": [], "MIXED": [start, start + 7_200_000],
                     "AHEAD": [start + 7_200_000], "BEHIND": [start - 7_200_000],
                     "PRICE": [start, start + 100] if changed else [start]}
            offsets = times.get(symbol, [start])
            rows = rt.page(start, len(offsets))
            rows["time_msc"] = offsets
            rows["time"] = rows["time_msc"] // 1000
            if symbol == "PRICE":
                rows["volume"] = 0
                rows["volume_real"] = 0
            if len(rows):
                head = {name: rows[-1][name].item() for name in rows.dtype.names}
                if symbol == "SAME":
                    head["flags"] ^= 8
                heads[symbol] = None if symbol == "STALE" else head
            fake.last = (1, "success")
            return rows[rows["time_msc"] >= lower][:count].copy()

        fake.copy_ticks_from = fetch
        fake.symbol_info_tick = heads.get
        sys.modules["MetaTrader5"] = fake
        self.addCleanup(sys.modules.pop, "MetaTrader5", None)
        self.assertEqual(self.dll.mt5bridge_initialize(None), 0)
        self.addCleanup(self.dll.mt5bridge_shutdown)
        sources = (rt.Mt5TickSourceRequest * len(names))(
            *(rt.Mt5TickSourceRequest(n.encode(), 0, 0) for n in names))
        req = rt.Mt5SubscriptionRequest(sources, len(names), 25, 16, 16, 0, 0, (0, 0))
        h = rt.Mt5SubscriptionHandle()
        self.assertEqual(self.dll.mt5bridge_subscribe_ticks(c.byref(req), c.byref(h)), 0)
        self.addCleanup(self.dll.mt5bridge_unsubscribe, h)

        @rt.FakeMt5RuntimeTests.event_callback_type
        def event(p, _):
            v = p.contents
            if v.type == rt.MT5_SUBSCRIPTION_TICK_BATCH:
                data = c.cast(v.ticks, c.POINTER(rt.Mt5Tick))
                seen[v.source_index].extend(data[j].time_msc for j in range(v.count))
            return 0

        def sample():
            self.assertGreaterEqual(self.dll.mt5bridge_process_events(128, event, None), 0)
            ages = {}
            for i, name in enumerate(names):
                d = rt.Mt5SubscriptionDiagnostics()
                self.assertEqual(self.dll.mt5bridge_subscription_source_diagnostics(h, i, c.byref(d)), 0)
                ages[name] = d.history_lag_ms
            return ages

        time.sleep(.30)
        initial = sample()
        changed = True
        time.sleep(1.40)
        aged = sample()
        self.assertEqual([len(s) for s in seen], [0, 1, 1, 0, 0, 1, 1, 1, 2])
        for ages in (initial, aged):
            self.assertEqual([ages[n] for n in ("EMPTY", "BEHIND")], [-1, -1])
            self.assertEqual([ages[n] for n in ("MIXED", "AHEAD")], [-2, -2])
            self.assertEqual([ages[n] for n in ("STALE", "SAME")], [-3, -3])
            self.assertGreaterEqual(ages["IPC"], 0)
        self.assertGreater(aged["QUIET"] - initial["QUIET"], 1200)
        self.assertAlmostEqual(aged["QUIET"] - aged["PRICE"], 100, delta=25)
