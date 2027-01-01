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

    def subscribe_pair(self, fake):
        """Create two readers before the fixture releases the first tick."""
        sys.modules["MetaTrader5"] = fake
        self.addCleanup(sys.modules.pop, "MetaTrader5", None)
        self.assertEqual(self.dll.mt5bridge_initialize(None), 0)
        self.addCleanup(self.dll.mt5bridge_shutdown)
        src = rt.Mt5TickSourceRequest(b"PAIR", 0, 0)
        req = rt.Mt5SubscriptionRequest(c.pointer(src), 1, 25, 1, 16, 0, 0, (0, 0))
        handles = [rt.Mt5SubscriptionHandle(), rt.Mt5SubscriptionHandle()]
        for h in handles:
            self.assertEqual(self.dll.mt5bridge_subscribe_ticks(c.byref(req), c.byref(h)), 0)
            self.addCleanup(self.dll.mt5bridge_unsubscribe, h)
        return handles

    def test_disconnect_survives_a_slow_pump(self):
        for success in (True, False):
            with self.subTest(reconnected=success):
                self.check_disconnect(success)
            self.doCleanups()

    def test_recovered_health_does_not_consume_a_readers_status(self):
        fake = rt.fake_module([])
        first = None
        fault = "empty"

        def fetch(symbol, when, count, flags):
            nonlocal first
            lower = round(when.timestamp() * 1000)
            if first is None:
                first = lower
            if fault == "timeout":
                fake.last = (4403, "loading")
                return None
            fake.last = (1, "success")
            return rt.page(first, int(fault != "empty" and lower <= first))

        def head(symbol):
            row = rt.page(first, 1)[0]
            row["time_msc"] += 7200000 if fault == "clock" else 0
            return {k: row[k].item() for k in row.dtype.names}

        fake.copy_ticks_from, fake.symbol_info_tick = fetch, head
        handles = self.subscribe_pair(fake)
        fault = None
        events = {h.id: [] for h in handles}
        errors = []

        def health(h):
            d = rt.Mt5SubscriptionDiagnostics()
            if self.dll.mt5bridge_subscription_source_diagnostics(h, 0, c.byref(d)):
                errors.append(h.id)
            return d

        @rt.FakeMt5RuntimeTests.event_callback_type
        def collect(pointer, _):
            event = pointer.contents
            d = health(event.handle)
            if d.history_lag_ms == -2:
                for other in handles:
                    if other.id != event.handle.id and health(other).history_lag_ms == -2:
                        errors.append(("leaked clock notice", other.id))
            events[event.handle.id].append((event.type, event.status, d.history_lag_ms == -2))
            return 0

        def wait(predicate, pump=False):
            until = time.monotonic() + 5
            while time.monotonic() < until:
                if pump:
                    self.assertGreaterEqual(self.dll.mt5bridge_process_events(16, collect, None), 0)
                if all(predicate(health(h)) for h in handles):
                    return
                time.sleep(.005)
            self.fail((fault, events, errors))

        def ready(d):
            return d.status == 1 and not d.last_mt5_error and d.history_lag_ms >= 0

        wait(ready, pump=True)
        for fault in ("clock", "timeout"):
            for log in events.values():
                log.clear()
            clock = fault == "clock"
            wait(lambda d: d.history_lag_ms == -2 if clock else d.status == 2 and d.last_mt5_error == 4403)
            fault = None
            wait(ready)  # Neither this nor repeated diagnostics may spend the pending notification.
            src = rt.Mt5TickSourceRequest(b"PAIR", 0, 0)
            req = rt.Mt5SubscriptionRequest(c.pointer(src), 1, 25, 1, 16, 0, 0, (0, 0))
            late = rt.Mt5SubscriptionHandle()
            self.assertEqual(self.dll.mt5bridge_subscribe_ticks(c.byref(req), c.byref(late)), 0)
            events[late.id] = []
            self.assertEqual(self.dll.mt5bridge_process_events(1, collect, None), 1)
            self.assertEqual(sum(map(len, events.values())), 1)
            # A bounded pump may stop right at the warning. No additional pump
            # should be needed to see the recovered source outside the callback.
            self.assertTrue(all(ready(health(h)) for h in handles))
            self.assertGreater(self.dll.mt5bridge_process_events(16, collect, None), 0)
            self.assertEqual(events.pop(late.id), [(1, 1, False)])
            self.assertEqual(self.dll.mt5bridge_unsubscribe(late), 0)
            for h in handles:
                expected = [(1, 1, True)] if clock else [(1, 2, False), (1, 1, False)]
                self.assertEqual(events[h.id], expected)
                d = health(h)
                self.assertTrue(ready(d))
                self.assertEqual((d.reconnects, d.history_rewrites, d.gap_reason), (0, 0, 0))
            self.assertEqual(self.dll.mt5bridge_process_events(16, collect, None), 0)
        self.assertFalse(errors)

    def check_disconnect(self, success):
        """A reset during a poll must reach both readers, even if initialize fails."""
        fake = rt.fake_module([])
        first = None
        active = False
        reset = False
        after = 0

        def fetch(symbol, when, count, flags):
            nonlocal first, reset, after
            lower = round(when.timestamp() * 1000)
            if first is None:
                first = lower
            if reset:
                reset = False
                fake.last = (-10004, "no connection")
                return None
            if fake.shutdown_calls:
                after += 1
            rows = rt.page(first, int(active) + bool(after))
            fake.last = (1, "success")
            return rows[rows["time_msc"] >= lower][:count].copy()

        fake.copy_ticks_from = fetch
        handles = self.subscribe_pair(fake)
        fake.initialize = lambda: success
        events = {h.id: [] for h in handles}
        active = True

        @rt.FakeMt5RuntimeTests.event_callback_type
        def collect(pointer, _):
            e = pointer.contents
            events[e.handle.id].append((e.type, e.status))
            return 0

        until = time.monotonic() + 5
        ready_tick = (rt.MT5_SUBSCRIPTION_TICK_BATCH, 1)
        while not all(ready_tick in log for log in events.values()) and time.monotonic() < until:
            self.dll.mt5bridge_process_events(16, collect, None)
            time.sleep(.005)
        for log in events.values():
            self.assertIn(ready_tick, log)
            log.clear()
        reset = True
        while after < 6 and time.monotonic() < until:
            time.sleep(.005)
        self.assertGreaterEqual(after, 6)
        for h in handles:
            d = rt.Mt5SubscriptionDiagnostics()
            self.assertEqual(self.dll.mt5bridge_subscription_diagnostics(h, c.byref(d)), 0)
            self.assertEqual((d.status, d.reconnects), (2, int(success)))
        self.assertEqual(self.dll.mt5bridge_process_events(16, collect, None), 6)
        for log in events.values():
            self.assertEqual(log, [(1, 2), (1, 1), ready_tick])

    def test_only_a_caught_up_member_may_use_a_matched_head(self):
        fake = rt.fake_module([])
        times = []
        size = 0
        reads = 0

        def fetch(symbol, when, count, flags):
            nonlocal reads
            lower = round(when.timestamp() * 1000)
            if not times:
                # Both prices have the same timestamp: comparing ages alone
                # cannot tell which logical reader has seen the new payload.
                times.append(lower)
            rows = rt.page(times[0], size)
            rows["time_msc"] = times[0]
            rows["bid"] += rows["volume"] * .001
            fake.last = (1, "success")
            if size:
                fake.symbol_info_tick = lambda _: {k: rows[-1][k].item() for k in rows.dtype.names}
                reads += 1
            return rows[rows["time_msc"] >= lower][:count].copy()

        fake.copy_ticks_from = fetch
        handles = self.subscribe_pair(fake)

        def age(h):
            d = rt.Mt5SubscriptionDiagnostics()
            self.assertEqual(self.dll.mt5bridge_subscription_diagnostics(h, c.byref(d)), 0)
            indexed = rt.Mt5SubscriptionDiagnostics()
            self.assertEqual(self.dll.mt5bridge_subscription_source_diagnostics(h, 0, c.byref(indexed)), 0)
            self.assertEqual(d.history_lag_ms < 0, indexed.history_lag_ms < 0)
            return d.history_lag_ms

        seen = []

        @rt.FakeMt5RuntimeTests.event_callback_type
        def event(p, _):
            if p.contents.type == rt.MT5_SUBSCRIPTION_TICK_BATCH:
                seen.append(p.contents.handle.id)
            return 0

        for size in (1, 2):
            previous = reads
            deadline = time.monotonic() + 5
            while reads < previous + 6 and time.monotonic() < deadline:
                time.sleep(.005)
            self.assertGreaterEqual(reads, previous + 6)
            if size == 2:
                self.assertEqual([age(h) for h in handles], [-3, -3])
                self.assertEqual(self.dll.mt5bridge_process_events(1, event, None), 1)
                for h in handles:
                    self.assertEqual(age(h) >= 0, h.id == seen[-1])
            self.assertGreaterEqual(self.dll.mt5bridge_process_events(32, event, None), 0)
            for h in handles:
                self.assertEqual(seen.count(h.id), size)
                self.assertGreaterEqual(age(h), 0)

        late = rt.Mt5SubscriptionHandle()
        src = rt.Mt5TickSourceRequest(b"PAIR", 0, 0)
        req = rt.Mt5SubscriptionRequest(c.pointer(src), 1, 25, 1, 16, 0, 0, (0, 0))
        self.assertEqual(self.dll.mt5bridge_subscribe_ticks(c.byref(req), c.byref(late)), 0)
        self.addCleanup(self.dll.mt5bridge_unsubscribe, late)
        self.assertGreaterEqual(self.dll.mt5bridge_process_events(32, event, None), 0)
        self.assertEqual(age(late), -1)
        self.assertNotIn(late.id, seen)

    def test_age_clock_and_head_are_independent(self):
        names = "EMPTY QUIET MIXED AHEAD BEHIND IPC STALE SAME PRICE BADHEAD NOCODE".split()
        fake = rt.fake_module([])
        since = {}
        heads = {}
        seen = [[] for _ in names]
        changed = False

        def fetch(symbol, when, count, flags):
            lower = round(when.timestamp() * 1000)
            start = since.setdefault(symbol, lower)
            if symbol == "IPC" and symbol not in heads:
                # CPython 3.11 time.time_ns() on Windows can lag the DLL's
                # precise UTC sample by a timer quantum, predating subscribe.
                if sys.platform == "win32":
                    stamp = c.c_uint64()
                    c.windll.kernel32.GetSystemTimePreciseAsFileTime(c.byref(stamp))
                    now = stamp.value // 10_000 - 11_644_473_600_000
                else:
                    now = time.time_ns() // 1_000_000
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
        def head(symbol):
            fake.last = {"BADHEAD": (-1, "failed"), "NOCODE": None}.get(symbol, (1, "success"))
            return heads.get(symbol)

        fake.symbol_info_tick = head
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
        self.assertEqual([len(s) for s in seen], [0, 1, 1, 0, 0, 1, 1, 1, 2, 1, 1])
        self.assertEqual(seen[names.index("IPC")], [since["IPC"]])
        for ages in (initial, aged):
            self.assertEqual([ages[n] for n in ("EMPTY", "BEHIND")], [-1, -1])
            self.assertEqual([ages[n] for n in ("MIXED", "AHEAD")], [-2, -2])
            for symbol in ("STALE", "SAME", "BADHEAD", "NOCODE"):
                self.assertEqual(ages[symbol], -3, symbol)
            self.assertGreaterEqual(ages["IPC"], 0)
        self.assertGreater(aged["QUIET"] - initial["QUIET"], 1200)
        self.assertAlmostEqual(aged["QUIET"] - aged["PRICE"], 100, delta=25)
