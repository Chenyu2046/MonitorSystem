import subprocess
import sys
import time
import unittest

from proc_metrics import Snapshot, delta, parse_stat, snapshot


def make_stat(pid=42, comm="odd name (go))x", state="R", user=12, system=8, start=123, rss=256):
    fields = [state] + ["0"] * 50
    for offset, value in ((11, user), (12, system), (19, start), (21, rss)):
        fields[offset] = str(value)
    return f"{pid} ({comm}) " + " ".join(fields)


class ProcMetricsTests(unittest.TestCase):
    def test_parse_delimiter_and_counters(self):
        self.assertEqual(parse_stat(make_stat(), 42, 11), Snapshot(11, 123, 20, 256))

    def test_reject_dead_wrong_or_negative(self):
        for text in (make_stat(state="Z"), make_stat(pid=43), make_stat(rss=-1), "42 (truncated) R"):
            with self.subTest(text=text), self.assertRaises(ValueError):
                parse_stat(text, 42, 11)

    def test_one_core_units_and_multi_thread_above_100(self):
        result = delta(Snapshot(0, 1, 20, 10), Snapshot(500000000, 1, 120, 512), 100, 4096)
        self.assertEqual(result, {"window_s": .5, "cpu_percent_one_core": 200.0, "rss_mib": 2.0})

    def test_reject_reused_pid_and_counter_reset_and_nonpositive_elapsed(self):
        previous = Snapshot(100, 1, 20, 10)
        for current in (Snapshot(101, 2, 21, 10), Snapshot(101, 1, 0, 10), Snapshot(100, 1, 21, 10)):
            with self.subTest(current=current), self.assertRaises(ValueError):
                delta(previous, current, 100, 4096)

    def test_real_owned_process_is_measured(self):
        process = subprocess.Popen([sys.executable, "-c", "while True: pass"])
        try:
            previous = snapshot(process.pid)
            time.sleep(.35)
            current = snapshot(process.pid)
            metrics = delta(previous, current)
            self.assertGreater(metrics["window_s"], .2)
            self.assertGreater(metrics["rss_mib"], 0)
            self.assertGreaterEqual(metrics["cpu_percent_one_core"], 0)
        finally:
            process.terminate()
            process.wait(timeout=3)


if __name__ == "__main__":
    unittest.main()
