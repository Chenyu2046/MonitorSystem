import os
from pathlib import Path
import tempfile
import time
import unittest

from host_metrics import HostUnavailable, HostWindowTracker, delta, parse_stat, snapshot
import proc_metrics


def text(aggregate, per_cpu):
    lines = ["cpu " + " ".join(map(str, aggregate))]
    lines.extend(f"cpu{cpu} " + " ".join(map(str, counters)) for cpu, counters in per_cpu)
    return "\n".join(lines + ["intr 123", "processes 456", "btime 123", ""])


class HostMetricTests(unittest.TestCase):
    def test_guest_is_not_double_counted_and_categories_are_distinct(self):
        before = [100, 50, 20, 130, 3, 2, 4, 1, 20, 10]
        increments = [10, 5, 5, 40, 10, 2, 3, 5, 4, 3]
        after = [x+y for x,y in zip(before, increments)]
        a = parse_stat(text(before, [(0, before)]), 1_000_000_000)
        b = parse_stat(text(after, [(0, after)]), 2_000_000_000)
        result = delta(a, b, 100)
        self.assertEqual(result["total_ticks"], 80)
        self.assertEqual(result["delta_ticks"]["guest"], 4)
        self.assertEqual(result["busy_percent_one_core"], 25)
        self.assertEqual(result["busy_percent"], 31.25)
        self.assertEqual(result["idle_percent"], 50)
        self.assertEqual(result["iowait_percent"], 12.5)
        self.assertEqual(result["steal_percent"], 6.25)
        self.assertEqual(result["capacity_cpu_equivalents"], .8)
        self.assertEqual(result["online_cpu_ids"], [0])

    def test_hotplug_and_hidden_per_cpu_counter_reset(self):
        before = [10]*10
        after = [20]*10
        a = parse_stat(text(before, [(0, before), (1, before)]), 0)
        for candidate, code in (([(0, after), (2, after)], "visible_cpu_set_changed"),
                                ([(0, [0]*10), (1, after)], "cpu_stat_counter_decreased")):
            b = parse_stat(text(after, candidate), 1_000_000_000)
            with self.subTest(candidate=candidate), self.assertRaisesRegex(HostUnavailable, code):
                delta(a, b, 100)

    def test_decreasing_iowait_is_not_silently_clamped(self):
        before = [10]*10
        after = [20]*10
        after[4] = 9
        a = parse_stat(text(before, [(0, before)]), 0)
        b = parse_stat(text(after, [(0, after)]), 1_000_000_000)
        with self.assertRaisesRegex(HostUnavailable, "cpu_stat_counter_decreased"):
            delta(a, b, 100)

    def test_nonfinite_or_out_of_kernel_range_is_rejected(self):
        values = [10]*10
        for timestamp in (float("nan"), float("inf"), 2**1000, -1):
            with self.subTest(timestamp=timestamp), self.assertRaisesRegex(HostUnavailable, "invalid_monotonic_timestamp"):
                parse_stat(text(values, [(0, values)]), timestamp)
        bad = values.copy()
        bad[0] = 2**64
        with self.assertRaisesRegex(HostUnavailable, "invalid_cpu_stat_counter"):
            parse_stat(text(bad, [(0, values)]), 1)

    def test_no_capacity_and_nonpositive_window(self):
        values = [10]*10
        a = parse_stat(text(values, [(0, values)]), 10)
        b = parse_stat(text(values, [(0, values)]), 20)
        with self.assertRaisesRegex(HostUnavailable, "zero_host_capacity_ticks"):
            delta(a, b, 100)
        with self.assertRaisesRegex(HostUnavailable, "nonpositive_host_window"):
            delta(a, a, 100)
        with self.assertRaisesRegex(HostUnavailable, "invalid_clock_ticks"):
            delta(a, b, 0)

    def test_reject_missing_duplicate_or_future_layout_and_bad_guest(self):
        base = [10]*10
        for raw in ("intr 123", "cpu 1 2 3", "cpu0 bad" + " 1"*9,
                    text(base, [(0, base), (0, base)]),
                    text(base, [(0, [10]*8+[11, 10])]),
                    text(base+[0], [(0, base)])):
            with self.subTest(raw=raw), self.assertRaises(HostUnavailable):
                parse_stat(raw, 1)

    def test_guest_delta_cannot_exceed_user_delta(self):
        before = [10, 10, 10, 10, 10, 10, 10, 10, 1, 1]
        after = [11, 11, 11, 11, 11, 11, 11, 11, 4, 2]
        a = parse_stat(text(before, [(0, before)]), 1)
        b = parse_stat(text(after, [(0, after)]), 2)
        with self.assertRaisesRegex(HostUnavailable, "inconsistent_guest_cpu_accounting"):
            delta(a, b, 100)

    def test_context_tracker_restarts_after_failed_read_without_spanning_gap(self):
        def record(t, counter):
            values = [counter]*10
            return parse_stat(text(values, [(0, values)]), t)
        values = iter([record(0, 1), HostUnavailable("proc_stat_unreadable"),
                       record(2_000_000_000, 3), record(3_000_000_000, 4)])
        def reader():
            result = next(values)
            if isinstance(result, HostUnavailable):
                raise result
            return result
        track = HostWindowTracker(0, 0, 4_000_000_000, reader=reader)
        for _ in range(2):
            result = track.sample()
            self.assertEqual(result, {"status":"unavailable", "source":"proc_stat", "reason":"proc_stat_unreadable"})
        result = track.sample()
        self.assertEqual((result["status"], result["window_s"], result["elapsed_s"]), ("ok", 1, 3))
        self.assertEqual(result["delta_ticks"]["user"], 1)

    def test_context_tracker_does_not_cross_phase_or_fabricate_short_window(self):
        def record(t, counter):
            values = [counter]*10
            return parse_stat(text(values, [(0, values)]), t)
        for phase_start, phase_end, a, b, code in (
            (1, 3_000_000_000, 0, 1_000_000_000, "host_window_crosses_phase_boundary"),
            (0, 1_000_000_000, 0, 1_000_000_001, "host_window_crosses_phase_boundary"),
            (0, 1_000_000_000, 0, 1, "irregular_host_observation_window")):
            sequence = iter([record(a,1),record(b,2)])
            result = HostWindowTracker(0, phase_start, phase_end, reader=lambda: next(sequence)).sample()
            self.assertEqual(result, {"status":"unavailable", "source":"proc_stat", "reason":code})

    def test_unreadable_stat_is_explicit(self):
        with tempfile.TemporaryDirectory() as directory:
            with self.assertRaisesRegex(HostUnavailable, "proc_stat_unreadable"):
                snapshot(Path(directory)/"not_present")

    def test_real_linux_process_and_visible_host_counters(self):
        process_before = proc_metrics.snapshot(os.getpid())
        host_before = snapshot()
        time.sleep(.15)
        host_after = snapshot()
        process_after = proc_metrics.snapshot(os.getpid())
        self.assertGreater(proc_metrics.delta(process_before, process_after)["window_s"], 0)
        try:
            measured = delta(host_before, host_after)
        except HostUnavailable as error:
            # Linux explicitly allows iowait to decrease; hotplug/reset also
            # invalidates a contextual window. Never manufacture a pass rate.
            self.assertIn(str(error), {"cpu_stat_counter_decreased", "visible_cpu_set_changed", "inconsistent_guest_cpu_accounting"})
        else:
            self.assertGreater(measured["total_ticks"], 0)
            self.assertAlmostEqual(sum(measured[name] for name in ("busy_percent", "idle_percent", "iowait_percent", "steal_percent")), 100)
            self.assertGreater(measured["online_cpu_count"], 0)


if __name__ == "__main__":
    unittest.main()
