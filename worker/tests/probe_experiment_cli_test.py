#!/usr/bin/env python3
"""Validate the actual Worker CLI, including invalid experiment configurations.

These tests never start a privileged probe, use a remote Manager, or assume
the host has the KernScope kernel modules. A successful live trial is separate.
"""

import argparse
import os
from pathlib import Path
import subprocess
import unittest


def run_worker(worker: Path, **overrides: str) -> subprocess.CompletedProcess:
    # Avoid inheriting unrelated deployment settings or prior experiment modes.
    env = {key: value for key, value in os.environ.items()
           if not key.startswith(("KERNSCOPE_", "MONITOR_"))}
    env.update(KERNSCOPE_DIAGNOSTIC_LOG="1", **overrides)
    return subprocess.run(
        [str(worker), "127.0.0.1:1", "1"],
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=15,
        check=False,
    )


class ProbeExperimentCliTest(unittest.TestCase):
    worker: Path
    no_ebpf: bool = False

    def assert_startup_rejected(self, error: str, **options: str):
        result = run_worker(self.worker, **options)
        self.assertEqual(result.returncode, 1, (result.stdout, result.stderr))
        self.assertIn(error, result.stderr)
        # No experiment run should be advertised before a successful startup.
        self.assertNotIn("[KernScopeExperiment]", result.stdout)
        self.assertNotIn("MonitorPusher started", result.stdout)

    def test_invalid_mode_rejected_at_real_entrypoint(self):
        for value in ("", "always_on", "Adaptive", "always-on "):
            with self.subTest(value=value):
                self.assert_startup_rejected(
                    "Invalid probe experiment options", KERNSCOPE_PROBE_MODE=value
                )

    def test_malformed_stack_setting_rejected_at_real_entrypoint(self):
        for value in ("", "true", "-1", "1 "):
            with self.subTest(value=value):
                self.assert_startup_rejected(
                    "Invalid probe experiment options",
                    KERNSCOPE_BENCH_DISABLE_STACK_PROFILING=value,
                )

    def test_no_ebpf_binary_cannot_claim_always_on(self):
        if not self.no_ebpf:
            self.skipTest("pass --no-ebpf for ENABLE_EBPF=OFF builds")
        self.assert_startup_rejected(
            "Always-on probe baseline requires ENABLE_EBPF=ON",
            KERNSCOPE_PROBE_MODE="always-on",
            KERNSCOPE_BENCH_DISABLE_STACK_PROFILING="1",
        )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("worker", type=Path)
    parser.add_argument("--no-ebpf", action="store_true")
    args = parser.parse_args()
    ProbeExperimentCliTest.worker = args.worker.resolve(strict=True)
    ProbeExperimentCliTest.no_ebpf = args.no_ebpf
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(ProbeExperimentCliTest)
    return 0 if unittest.TextTestRunner(verbosity=2).run(suite).wasSuccessful() else 1


if __name__ == "__main__":
    raise SystemExit(main())
