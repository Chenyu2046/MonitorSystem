import os
import sys
import time
import unittest

from cpu_load import CpuLoad
from owned_process import ManagedProcess
from proc_metrics import delta


class ProcessTests(unittest.TestCase):
    def test_owned_child_readiness_and_sanitized_logs(self):
        code = ('import time; print("READY",flush=True); print("secret=NEVER_STORE",flush=True); '
                'print("[KernScopeRpc] sample_sequence=2 success=1 monotonic_ns=99 grpc_code=0 retry_count=0 rpc_total_us=10",flush=True); time.sleep(10)')
        process = ManagedProcess([sys.executable, "-c", code], env=os.environ.copy(), ready_line="READY")
        try:
            self.assertTrue(process.ready.wait(2))
        finally:
            process.stop(.5)
        records, errors = process.snapshot()
        self.assertEqual(errors, 0)
        self.assertEqual(records, [("rpc", 99, {"sample_sequence": 2, "success": True, "grpc_code": 0, "retry_count": 0, "rpc_total_us": 10})])
        self.assertNotIn("NEVER_STORE", str(records))
        self.assertIsNotNone(process.poll())

    def test_bad_or_oversized_evidence_is_counted(self):
        code = ('print("x"*70000+"[KernScopeRpc] sample_sequence=2 success=1 monotonic_ns=99 grpc_code=0 retry_count=0 rpc_total_us=10"); '
                'print("[KernScopeRpc] sample_sequence=2 success=2 monotonic_ns=99 grpc_code=0 retry_count=0 rpc_total_us=10")')
        process = ManagedProcess([sys.executable, "-c", code], env=os.environ.copy())
        process.process.wait(timeout=5)
        process.stop()
        self.assertEqual(process.snapshot(), ([], 2))

    def test_load_child_is_bounded_and_uses_owned_process_accounting(self):
        cpu = min(os.sched_getaffinity(0))
        load = CpuLoad([cpu], .5, os.environ.copy(), setup_s=.7)
        try:
            time.sleep(max(0, (load.start_ns - time.monotonic_ns()) / 1e9) + .05)
            prior = load.counters()[0]
            time.sleep(.2)
            next_snapshot = load.counters()[0]
            self.assertTrue(load.alive())
            self.assertGreater(delta(prior, next_snapshot)["window_s"], 0)
            load.children[0].wait(timeout=2)
            self.assertEqual(load.children[0].returncode, 0)
        finally:
            load.stop()
        self.assertFalse(load.alive())

    def test_invalid_workload_input_launches_no_children(self):
        with self.assertRaises(ValueError):
            CpuLoad([], 1, os.environ.copy())
        with self.assertRaises(ValueError):
            CpuLoad([min(os.sched_getaffinity(0))], 301, os.environ.copy())


if __name__ == "__main__":
    unittest.main()
