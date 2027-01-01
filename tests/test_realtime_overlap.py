"""Exercise inclusive live pagination across several complete two-read epochs."""
import ctypes as c
import sys
import threading
import time
import unittest

from tests import test_fake_mt5_runtime as rt


class OverlapTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        rt.FakeMt5RuntimeTests.setUpClass()
        cls.dll = rt.FakeMt5RuntimeTests.module
        cls.callback = rt.FakeMt5RuntimeTests.event_callback_type

    def observe(self, timestamps, reads, *, errors=None, capacities=(32,), slow_read=None,
                batch=1, wait_for_gap=(), rewrites=None, pages=None):
        """A letter is a whole payload; repeating one means identical occurrences."""
        fake = rt.fake_module([])
        polls = []
        delivered = threading.Semaphore(0)
        missed = []

        def fetch(symbol, when, count, flags):
            lower = round(when.timestamp() * 1000)
            polls.append(lower)
            n = len(polls)
            # Hold the next fake page until the reader has acknowledged the previous
            # change. Otherwise multiple source epochs can legitimately share one GAP.
            if n in wait_for_gap and not delivered.acquire(timeout=max(0, deadline - time.monotonic())):
                missed.append(n)
            if n == slow_read:
                time.sleep(1.05)  # Make the next overlap start beyond the last delivery.
            image = ("", "") + reads
            pick = [ord(ch) - ord("A") for ch in image[min(n, len(image)) - 1]]
            rows = rt.page(polls[0], len(timestamps))
            rows["time_msc"] = [polls[0] + offset for offset in timestamps]
            rows["time"] = rows["time_msc"] // 1000
            rows = rows[pick]
            fake.last = ((errors or {}).get(n, 1), "fixture")
            result = rows[rows["time_msc"] >= lower][:count].copy()
            if pages is not None:
                pages.append((lower - polls[0], count, len(result), int((result["volume"] == 0).sum())))
            return result

        fake.copy_ticks_from = fetch
        sys.modules["MetaTrader5"] = fake
        self.addCleanup(sys.modules.pop, "MetaTrader5", None)
        self.assertEqual(self.dll.mt5bridge_initialize(None), 0)
        self.addCleanup(self.dll.mt5bridge_shutdown)
        src = rt.Mt5TickSourceRequest(b"PAIR", 0, 0)
        consumers = {}
        handles = []
        deadline = time.monotonic() + 5
        for capacity in capacities:
            req = rt.Mt5SubscriptionRequest(c.pointer(src), 1, 25, batch, capacity, 0, 0, (0, 0))
            handle = rt.Mt5SubscriptionHandle()
            self.assertEqual(self.dll.mt5bridge_subscribe_ticks(c.byref(req), c.byref(handle)), 0)
            self.addCleanup(self.dll.mt5bridge_unsubscribe, handle)
            handles.append(handle)
            consumers[handle.id] = ([], [])

        @self.callback
        def collect(event, user):
            data = event.contents
            seen, gaps = consumers[data.handle.id]
            if data.type == rt.MT5_SUBSCRIPTION_GAP:
                gaps.append((data.gap_reason, data.recovery_from_msc - polls[0],
                             data.recovery_to_msc - polls[0], data.dropped))
                delivered.release()
            if data.type == rt.MT5_SUBSCRIPTION_TICK_BATCH:
                ticks = c.cast(data.ticks, c.POINTER(rt.Mt5Tick))
                seen.extend((ticks[j].time_msc - polls[0], ticks[j].volume)
                            for j in range(data.count))
            return 0

        required = len(reads) + 10
        while len(polls) < required and time.monotonic() < deadline:
            time.sleep(.005)
            if len(capacities) == 1:
                self.assertGreaterEqual(self.dll.mt5bridge_process_events(64, collect, None), 0)
        self.assertEqual(missed, [])
        self.assertGreaterEqual(len(polls), required)
        self.assertGreaterEqual(self.dll.mt5bridge_process_events(64, collect, None), 0)
        if rewrites is not None:
            for handle in handles:
                diag = rt.Mt5SubscriptionDiagnostics()
                self.assertEqual(self.dll.mt5bridge_subscription_source_diagnostics(
                    handle, 0, c.byref(diag)), 0)
                self.assertEqual(diag.history_rewrites, rewrites)
        return list(consumers.values())

    def check_stable(self, times, reads, expected, **kwargs):
        (seen, gaps), = self.observe(times, reads, **kwargs)
        self.assertEqual(gaps, [])
        self.assertEqual(seen, [(times[i], i) for i in expected])

    def test_later(self):
        self.check_stable([0, 1], ("A", "AB"), [0, 1])

    def test_same_time(self):
        self.check_stable([0, 0], ("A", "AB"), [0, 1])

    def test_tail_growth_at_the_forward_cursor_is_part_of_the_next_check(self):
        # An occurrence first delivered by the tail at T is already known
        # when the next forward request starts at T, even without a new credit.
        for pair in ("AA", "AB"):
            for error in (None, 4403):
                with self.subTest(pair=pair, error=error):
                    errors = {6: error} if error else None
                    (seen, gaps), = self.observe([0, 0, 1], ("A", pair, "A", pair, pair + "C"),
                                                 errors=errors, rewrites=1)
                    self.assertEqual(seen, [(0, 0), (0, int(pair == "AB")), (1, 2)])
                    self.assertEqual(gaps, [(rt.MT5_GAP_SOURCE_INCONSISTENCY, 0, 0, 0)])
                self.doCleanups()

    def test_identical(self):
        self.check_stable([0], ("A", "AA"), [0, 0])

    def test_stable_control(self):
        self.check_stable([0, 1], ("AB", "AB"), [0, 1])

    def test_skip_middle_control(self):
        self.check_stable([0, 1, 2], ("A", "AB", "AC", "ABC"), [0, 1, 2])

    def test_interleaved_rows_in_one_epoch(self):
        self.check_stable([0, 1, 2], ("AC", "ABC"), [0, 1, 2])

    def test_row_removed_during_same_epoch(self):
        (seen, gaps), = self.observe([0, 1], ("AB", "A"))
        self.assertEqual(seen, [(0, 0), (1, 1)])
        self.assertEqual(gaps, [(rt.MT5_GAP_SOURCE_INCONSISTENCY, 1, 1, 0)])

    def test_empty_forward(self):
        self.check_stable([0, 1], ("", "AB"), [0, 1])

    def test_empty_forward_after_tail_only_delivery(self):
        (seen, gaps), = self.observe([0, 1], ("", "A", "", "A", "AB"), rewrites=1)
        self.assertEqual(seen, [(0, 0), (1, 1)])
        self.assertEqual(gaps, [(rt.MT5_GAP_SOURCE_INCONSISTENCY, 0, 0, 0)])

    def test_loss_within_forward_then_interrupted_tail(self):
        full = "A" * 1024
        (seen, gaps), = self.observe([0, 1], (full, full[:-1], "", "B"),
                                     errors={5: 4403}, batch=128, rewrites=1)
        self.assertEqual(seen, [(1, 1)])
        self.assertEqual([gap[:2] for gap in gaps], [(rt.MT5_GAP_SOURCE_INCONSISTENCY, 0)])

    def test_tail_growth_at_cursor_then_failure_on_a_later_page(self):
        # Forward crossed the accepted pair on a full page, then failed on B.
        reads = ("A", "AA", "A" + "B" * 1024, "", "AA", "AAC")
        (seen, gaps), = self.observe([0, 1, 2], reads, errors={6: 4403}, rewrites=1)
        self.assertEqual(seen, [(0, 0), (0, 0), (2, 2)])
        self.assertEqual(gaps, [(rt.MT5_GAP_SOURCE_INCONSISTENCY, 0, 0, 0)])

    def test_boundary_rotation(self):
        self.check_stable([0, 0], ("AA", "AAB", "BAA", "ABAA", "BAAA"), [0, 0, 1, 0])

    def test_delayed_forward_after_tail_expired(self):
        self.check_stable([0, 1], ("A", "AB", "AB"), [0, 1], slow_read=4)

    def test_inclusive_forward_crosses_a_rewritten_boundary(self):
        # A pause in the first tail moves the next tail beyond A. Only
        # the inclusive forward pass can witness its loss while crossing to B.
        for before, after in (("A", "B"), ("AA", "AB"), ("AC", "AAB")):
            with self.subTest(before=before, after=after):
                both = self.observe([0, 1, 0], (before, before, after, after, before + "B"),
                                    slow_read=4, capacities=(32, 16))
                expected = [(0, ord(ch) - ord("A")) for ch in before]
                if after == "AAB":
                    expected.append((0, 0))  # Replacement is a new occurrence.
                for seen, gaps in both:
                    self.assertEqual(seen, expected + [(1, 1)])
                    self.assertEqual(len(gaps), 1)
                    reason, left, right, lost = gaps[0]
                    self.assertEqual((reason, left, lost), (rt.MT5_GAP_SOURCE_INCONSISTENCY, 0, 0))
                    self.assertGreaterEqual(right, 0)
            self.doCleanups()

    def test_forward_growth_and_rotation_after_tail_expired(self):
        self.check_stable([0, 0, 1], ("AAB", "AAB", "BAAAC"), [0, 0, 1, 0, 2], slow_read=4)

    def test_short_inclusive_reply_after_tail_expired(self):
        for short in ("A", ""):
            with self.subTest(short=short):
                pages = []
                reads = ("AA", "AA") + (short,) * 6 + ("AAB",)
                (seen, gaps), = self.observe([0, 1], reads, slow_read=4, pages=pages, rewrites=1)
                self.assertEqual(pages[4:10:2], [(0, 1026, len(short), len(short))] * 3)
                self.assertTrue(all(left > 0 for left, *_ in pages[5:10:2]))
                self.assertEqual(pages[10], (0, 1026, 3, 2))
                self.assertEqual(seen, [(0, 0), (0, 0), (1, 1)])
                self.assertEqual(gaps, [(rt.MT5_GAP_SOURCE_INCONSISTENCY, 0, 0, 0)])
            self.doCleanups()

    def test_restored_credit_can_disappear_again_outside_tail(self):
        reads = ("AA", "AA", "A", "", "AA", "", "A", "", "AAB")
        (seen, gaps), = self.observe([0, 1], reads, slow_read=4, rewrites=2, wait_for_gap=(7,))
        self.assertEqual(seen, [(0, 0), (0, 0), (1, 1)])
        self.assertEqual(gaps, [(rt.MT5_GAP_SOURCE_INCONSISTENCY, 0, 0, 0)] * 2)

    def test_tail_can_lose_a_restored_but_not_republished_row(self):
        # A stable single A is not a second loss. Seeing both again on
        # forward and only one in the same epoch's tail is a new contradiction.
        reads = ("AA", "AA", "A", "A", "A", "A", "AA", "A", "AAB")
        (seen, gaps), = self.observe([0, 1], reads, rewrites=2, wait_for_gap=(7,))
        self.assertEqual(seen, [(0, 0), (0, 0), (1, 1)])
        self.assertEqual(gaps, [(rt.MT5_GAP_SOURCE_INCONSISTENCY, 0, 0, 0)] * 2)

    def test_partial_restoration_behind_frontier_widens_repair(self):
        # A was entirely absent in the first tail. Restoring one of the
        # two credited A's must not hide that change behind the loss of B.
        (seen, gaps), = self.observe([0, 1], ("AA", "B", "A", "A"), rewrites=2, wait_for_gap=(5,))
        self.assertEqual(seen, [(0, 0), (0, 0), (1, 1)])
        self.assertEqual(gaps, [(rt.MT5_GAP_SOURCE_INCONSISTENCY, 0, to, 0) for to in (0, 1)])

    def test_expanding_tail_does_not_repeat_forward_loss(self):
        (seen, gaps), = self.observe([0, 1], ("AA", "AA", "AB"), slow_read=4)
        self.assertEqual(seen, [(0, 0), (0, 0), (1, 1)])
        self.assertEqual(len(gaps), 1)

    def test_tail_failure_cannot_erase_a_clean_forward_contradiction(self):
        (seen, gaps), = self.observe([0, 1], ("A", "A", "B", "B", "AB"), errors={6: 4403})
        self.assertEqual(seen, [(0, 0), (1, 1)])
        self.assertEqual([gap[:2] for gap in gaps], [(rt.MT5_GAP_SOURCE_INCONSISTENCY, 0)])

    def test_late_forward_insertion_after_tail_expired(self):
        # A is the forward cursor, but the tail has already delivered C.
        # The next forward pass alone can see B after the pause.
        (seen, gaps), = self.observe([0, 1, 2], ("A", "AC", "ABC", "ABC"), slow_read=4)
        self.assertEqual(seen, [(0, 0), (2, 2), (1, 1)])
        self.assertEqual(gaps, [(rt.MT5_GAP_SOURCE_INCONSISTENCY, 1, 2, 0)])

    def test_full_page_of_identical_occurrences_then_new_bucket(self):
        image = "A" * 1030 + "B"
        self.check_stable([0, 1], (image,), [0] * 1030 + [1], batch=128)

    def test_full_tail_page_while_forward_still_empty(self):
        image = "A" * 1025
        self.check_stable([0], ("", image), [0] * 1025, batch=128)

    def test_full_reordered_tie_must_wait_for_the_whole_bucket(self):
        first, rotated = "A" * 1024, "B" * 2048
        self.check_stable([0, 0], (first, rotated, rotated + first),
                          [0] * 1024 + [1] * 2048, batch=128, rewrites=0)

    def test_short_final_page_at_the_same_dense_timestamp(self):
        full = "A" * 1024
        for tail in (False, True):
            for short in (full[1:], ""):
                with self.subTest(tail=tail, remaining=len(short)):
                    pages = []
                    # Initial full forward and tail reads each need two pages.
                    index = 8 if tail else 6
                    reads = (full,) * (index - 2) + (short, full, full + "B")
                    (seen, gaps), = self.observe([0, 1], reads, batch=128, pages=pages, rewrites=1)
                    self.assertEqual(pages[index], (0, 2048, len(short), len(short)))
                    if tail:
                        self.assertEqual(pages[index - 1], (0, 1024, 1024, 1024))
                    self.assertEqual(seen, [(0, 0)] * 1024 + [(1, 1)])
                    self.assertEqual(gaps, [(rt.MT5_GAP_SOURCE_INCONSISTENCY, 0, 0, 0)])
                self.doCleanups()

    def test_shortfall_survives_partial_epoch_without_publishing_error_rows(self):
        for code in (4403, -10004):
            with self.subTest(code=code):
                (seen, gaps), = self.observe([0, 1, 2], ("AA", "AA", "", "C", "AAB"),
                                             errors={6: code}, rewrites=1)
                self.assertEqual(seen, [(0, 0), (0, 0), (1, 1)])
                self.assertEqual([gap[:2] for gap in gaps], [(rt.MT5_GAP_SOURCE_INCONSISTENCY, 0)])
            self.doCleanups()

    def test_intra_pass_shrink_on_second_page(self):
        # A full first page alone proves no loss. The second page crosses
        # that bucket after returning one fewer A. Restoration in the same
        # epoch coalesces, but a later epoch reports a distinct insertion.
        full = "A" * 1024
        shrunk = full[1:] + "B"
        for prefix, final, changes in (((), full + "B", 1), (("",), shrunk, 1),
                                       (("",), full + "B", 2)):
            with self.subTest(tail=bool(prefix), restored=final != shrunk):
                (seen, gaps), = self.observe(
                    [0, 1], prefix + (full, shrunk, final), batch=128, rewrites=changes,
                    wait_for_gap=(6,) if changes == 2 else ())
                self.assertEqual(seen, [(0, 0)] * 1024 + [(1, 1)])
                self.assertEqual([gap[:2] for gap in gaps],
                                 [(rt.MT5_GAP_SOURCE_INCONSISTENCY, 0)] * changes)
            self.doCleanups()

    def test_error_rows_are_never_published(self):
        for code in (-1, 0):
            with self.subTest(code=code):
                self.check_stable([0, 1], ("A", "", "B", "B"), [1], errors={3: code})
            self.doCleanups()

    def test_partial_retry_does_not_repeat_a_stable_shortfall(self):
        # Only the forward response is clean. Neither failed tail may
        # publish C or cause an unchanged single A to be reported twice.
        reads = ("AA", "AA", "A", "C", "A", "C", "A", "A", "AAB")
        (seen, gaps), = self.observe([0, 1, 2], reads, errors={6: 4403, 8: -10004}, rewrites=1)
        self.assertEqual(seen, [(0, 0), (0, 0), (1, 1)])
        self.assertEqual(gaps, [(rt.MT5_GAP_SOURCE_INCONSISTENCY, 0, 0, 0)])

    def test_partial_never_spends_credit(self):
        for code in (4403, -10005):
            with self.subTest(code=code):
                self.check_stable([0, 1, 2], ("A", "AB", "ABC", "ABC", "ABC"),
                                  [0, 1, 2], errors={6: code})
            self.doCleanups()

    def test_late_insert_then_delete_then_restore(self):
        reads = ("AC", "AC", "ABC", "ABC", "AC", "AC", "AC", "AC", "ABC", "ABC")
        # Pump before deletion and restoration, then repeat with two readers
        # deferred until all three changes have occurred.
        for capacities, waits, events in (((32,), (7, 11), 3), ((32, 32), (), 1)):
            with self.subTest(capacities=capacities):
                readers = self.observe([0, 1, 2], reads, capacities=capacities,
                                       wait_for_gap=waits, rewrites=3)
                for seen, gaps in readers:
                    self.assertEqual(seen, [(0, 0), (2, 2), (1, 1)])
                    self.assertEqual(gaps, [(rt.MT5_GAP_SOURCE_INCONSISTENCY, 1, 2, 0)] * events)
            self.doCleanups()

    def test_shared_ring_respects_individual_backlogs(self):
        large, small = self.observe([0, 1, 2], ("A", "ABC"), capacities=(32, 1))
        self.assertEqual(large, ([(0, 0), (1, 1), (2, 2)], []))
        self.assertEqual(small[0], [(2, 2)])
        self.assertEqual([(r, lost) for r, _, _, lost in small[1]], [(1, 2)])
