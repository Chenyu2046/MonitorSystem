from pathlib import Path
import tempfile
import unittest

from host_context import cgroup_cpu_quota, environment_context, parse_cpu_max


class QuotaTests(unittest.TestCase):
    def test_parse_limits(self):
        self.assertIsNone(parse_cpu_max("max 100000\n"))
        self.assertEqual(parse_cpu_max("150000 100000"), 1.5)
        for raw in ("max", "max 0", "-1 10", "0 20", "bad 10", "1 inf", "1 2 3"):
            with self.subTest(raw=raw), self.assertRaises(ValueError):
                parse_cpu_max(raw)

    def test_nested_quota_respects_tightest_visible_ancestor(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)/"cg"
            leaf = root/"a"/"b"
            leaf.mkdir(parents=True)
            (root/"cgroup.controllers").write_text("cpu memory")
            (root/"a"/"cpu.max").write_text("100000 100000")
            (leaf/"cpu.max").write_text("250000 100000")
            membership = Path(tmp)/"proc_cgroup"
            membership.write_text("0::/a/b\n")
            self.assertEqual(cgroup_cpu_quota(membership, root), {"cpu_quota_status":"limited", "cpu_quota_cores":1.0})
            # The mount may expose a delegated root that itself has a limit.
            (root/"cpu.max").write_text("50000 100000")
            self.assertEqual(cgroup_cpu_quota(membership, root)["cpu_quota_cores"], .5)

    def test_unlimited_not_confused_with_missing_nested_metadata(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)/"cg"
            leaf = root/"a"
            leaf.mkdir(parents=True)
            (root/"cgroup.controllers").write_text("cpu memory")
            (leaf/"cpu.max").write_text("max 100000")
            membership = Path(tmp)/"proc_cgroup"
            membership.write_text("0::/a\n")
            self.assertEqual(cgroup_cpu_quota(membership, root), {"cpu_quota_status":"unlimited", "cpu_quota_cores":None})
            (leaf/"cpu.max").unlink()
            self.assertEqual(cgroup_cpu_quota(membership, root), {"cpu_quota_status":"unavailable", "cpu_quota_cores":None})

    def test_invalid_or_nonunified_membership_fails_closed(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)/"cg"
            root.mkdir()
            (root/"cgroup.controllers").write_text("cpu")
            p = Path(tmp)/"proc_cgroup"
            for value in ("5:cpu:/old\n", "0::/../outside", "0::relative", "0::/\n0::/other"):
                p.write_text(value)
                self.assertEqual(cgroup_cpu_quota(p, root), {"cpu_quota_status":"unavailable", "cpu_quota_cores":None})

    def test_real_context_is_sanitized_and_quota_states_consistent(self):
        result = environment_context()
        self.assertEqual(set(result), {"host_cpu_context_scope", "host_cpu_online_count", "cpu_quota_status", "cpu_quota_cores"})
        self.assertEqual(result["host_cpu_context_scope"], "proc_stat_visible_cpu_set")
        self.assertIn(result["cpu_quota_status"], {"limited", "unlimited", "unavailable"})
        if result["cpu_quota_status"] == "limited":
            self.assertGreater(result["cpu_quota_cores"], 0)
        else:
            self.assertIsNone(result["cpu_quota_cores"])


if __name__ == "__main__":
    unittest.main()
