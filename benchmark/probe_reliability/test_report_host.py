"""Host context verifier fixture tests, not measured experiment data."""
import copy
import unittest

import report_host


def fixture_window(end=1):
    ticks = {"user": 40, "nice": 10, "system": 20, "idle": 100,
             "iowait": 10, "irq": 5, "softirq": 5, "steal": 10,
             "guest": 15, "guest_nice": 3}
    return {"status": "ok", "source": "proc_stat", "elapsed_s": end, "window_s": 1,
            "online_cpu_ids": [0, 1], "online_cpu_count": 2, "delta_ticks": ticks,
            "total_ticks": 200, "busy_percent": 40, "idle_percent": 50,
            "iowait_percent": 5, "steal_percent": 5,
            "busy_percent_one_core": 80, "capacity_cpu_equivalents": 2}


def environment():
    return {"host_cpu_context_scope": "proc_stat_visible_cpu_set",
            "host_cpu_online_count": 2, "clock_ticks": 100,
            "cpu_quota_status": "limited", "cpu_quota_cores": 1.5}


def arm_fixture():
    boundaries = {"idle": [0, 10], "load": [10, 20], "recovery": [20, 30]}
    rows = [{"phase": phase, "host_cpu": fixture_window(end)}
            for phase, (start, finish) in boundaries.items()
            for end in range(start+1, finish+1)]
    return {"phase_boundaries_s": boundaries, "samples": rows}


class HostAccountingTests(unittest.TestCase):
    def verify(self, window):
        return report_host.verify_window(window, start=0, end=1, previous_end=0,
                                         cadence=1, online_count=2, clock_ticks=100)

    def test_guest_is_not_double_counted_and_steal_iowait_separate(self):
        result = self.verify(fixture_window())
        self.assertEqual(result["tick_total"], 200)
        self.assertEqual(result["tick_busy"], 80)
        self.assertEqual(result["busy_percent"], 40)
        self.assertEqual(result["busy_percent_one_core"], 80)

    def test_detect_forged_or_inconsistent_derived_values(self):
        for key, value in (("total_ticks", 218), ("busy_percent", 49),
                           ("busy_percent_one_core", 800),
                           ("capacity_cpu_equivalents", 9), ("window_s", 0)):
            with self.subTest(key=key):
                row = fixture_window()
                row[key] = value
                with self.assertRaises(report_host.HostContextError):
                    self.verify(row)

    def test_reject_guest_exceeding_inclusive_counters_and_nonfinite(self):
        row = fixture_window()
        row["delta_ticks"]["guest"] = 41
        with self.assertRaises(report_host.HostContextError):
            self.verify(row)
        row = fixture_window()
        row["busy_percent"] = float("nan")
        with self.assertRaises(report_host.HostContextError):
            self.verify(row)

    def test_reject_repeated_CPU_ids_and_cross_boundary_windows(self):
        for key, value in (("online_cpu_ids", [0, 0]), ("elapsed_s", 1.2),
                           ("online_cpu_count", 3)):
            with self.subTest(key=key):
                row = fixture_window()
                row[key] = value
                with self.assertRaises(report_host.HostContextError):
                    self.verify(row)

    def test_context_requires_coverage_and_stable_host_view(self):
        arm = arm_fixture()
        result = report_host.host_context(arm, environment(), {"sample_interval_s": 1})
        self.assertEqual(result["status"], "available")
        self.assertEqual(result["metrics"]["idle"]["host_busy_mean_pct"], 40)
        for row in arm["samples"][:4]:
            row["host_cpu"] = {"status": "unavailable", "source": "proc_stat", "reason": "counter_reset"}
        self.assertEqual(report_host.host_context(arm, environment(), {"sample_interval_s": 1})["status"],
                         "unavailable")
        arm = arm_fixture()
        arm["samples"][10]["host_cpu"]["online_cpu_ids"] = [2, 3]
        self.assertEqual(report_host.host_context(arm, environment(), {"sample_interval_s": 1})["status"],
                         "unavailable")

    def test_unavailable_context_does_not_supply_fake_zero(self):
        arm = arm_fixture()
        arm["samples"][0]["host_cpu"] = {"status": "unavailable", "source": "proc_stat",
                                         "reason": "reset", "busy_percent": 0}
        context = report_host.host_context(arm, environment(), {"sample_interval_s": 1})
        self.assertEqual(context["metrics"], {})
        self.assertIn("fake", context["reason"])


if __name__ == "__main__":
    unittest.main()
