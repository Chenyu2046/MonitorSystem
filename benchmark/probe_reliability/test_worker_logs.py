import unittest

from worker_logs import ALL_PROBES, parse_line


def observation(requested=("TCP",), attached=("TCP",), state="SUSPECT", seq=2, now=123):
    active = ",".join(f"{p}:{'attached' if p in attached else 'failed'}" for p in requested)
    parts = ["[KernScope]", "timestamp_ms=456", f"state={state}", "state_before=NORMAL",
             f"sample_sequence={seq}", f"monotonic_ns={now}", f"active_probes={active}",
             f"probes_ready={int(requested == attached)}", f"snapshot_ok={int(requested == attached)}"]
    for p in ALL_PROBES:
        parts.extend((f"{p}_requested={int(p in requested)}", f"{p}_attached={int(p in attached)}",
                      f"{p}_available={int(p in attached)}", f"{p}_snapshot_ok={int(p not in requested or p in attached)}",
                      f"{p}_attach_error=0", f"{p}_snapshot_error=0", f"{p}_retry_count=0"))
    return " ".join(parts)


class LogTests(unittest.TestCase):
    def test_startup_confirmation(self):
        kind, when, row = parse_line("[KernScopeExperiment] schema_version=1 probe_mode=always-on stack_profiling_enabled=0 normal_interval_ms=1000 suspect_interval_ms=1000 diagnostic_interval_ms=1000 ebpf_compiled=1 profiling_duration_sec=15 profiling_sample_hz=49 cooldown_sec=10", 10)
        self.assertEqual((kind, when, row["probe_mode"], row["ebpf_compiled"]), ("startup", 10, "always-on", True))
        self.assertFalse(row["stack_profiling_enabled"])

    def test_observation_uses_producer_time_and_explicit_flags(self):
        kind, when, row = parse_line(observation(("TCP", "BLOCK_IO"), ("TCP",)), 999)
        self.assertEqual((kind, when, row["sample_sequence"]), ("observation", 123, 2))
        self.assertEqual(row["failed"], ["BLOCK_IO"])
        self.assertEqual(row["probe_snapshot_ok"], ["TCP"])
        self.assertFalse(row["ready"])
        self.assertFalse(row["probe_status"]["BLOCK_IO"]["attached"])

    def test_no_requested_probes_correctly_parsed(self):
        _, _, row = parse_line(observation((), (), "NORMAL"), 1)
        self.assertEqual(row["attached"], [])
        self.assertTrue(row["ready"])

    def test_lifecycle_producer_timestamp_and_rpc(self):
        row = parse_line("[KernScopeProbe] timestamp_ms=456 mode=always-on probe=TCP event=attached error=0 monotonic_ns=42", 123)
        self.assertEqual(row, ("lifecycle", 42, {"mode": "always-on", "probe": "TCP", "event": "attached", "error": 0}))
        self.assertEqual(parse_line("[KernScopeRpc] sample_sequence=2 success=1 monotonic_ns=99 grpc_code=0 retry_count=0 rpc_total_us=177", 123),
                         ("rpc", 99, {"sample_sequence": 2, "success": True,
                                      "grpc_code": 0, "retry_count": 0, "rpc_total_us": 177}))

    def test_unrelated_and_unknown_log_fields_not_persisted(self):
        self.assertIsNone(parse_line("host=sensitive secret=value"))
        row = parse_line(observation() + " extra_identifier=sensitive", 1)[2]
        self.assertNotIn("extra_identifier", row)
        self.assertNotIn("sensitive", str(row))

    def test_bad_contract_is_not_relabelled_as_success(self):
        for text in (observation() + " state=NORMAL", observation().replace("TCP_attached=1", "TCP_attached=2"),
                     observation().replace("monotonic_ns=123", "unsupported=123"),
                     observation().replace("active_probes=TCP:attached", "active_probes=TCP:failed"),
                     observation().replace("TCP_available=1", "TCP_available=0")):
            with self.subTest(text=text), self.assertRaises((ValueError, KeyError)):
                parse_line(text, 1)


    def test_rejects_ambiguous_probe_and_rpc_success(self):
        bad = (
            observation().replace("TCP_attach_error=0", "TCP_attach_error=-5"),
            observation().replace("TCP_snapshot_error=0", "TCP_snapshot_error=-5"),
            observation().replace("probes_ready=1", "probes_ready=0"),
            observation().replace("TCP_retry_count=0", "TCP_retry_count=2"),
            "[KernScopeRpc] sample_sequence=2 success=1 monotonic_ns=99 grpc_code=14 retry_count=1 rpc_total_us=300",
            "[KernScopeRpc] sample_sequence=2 success=1 monotonic_ns=99 grpc_code=0 retry_count=-1 rpc_total_us=300",
        )
        for line in bad:
            with self.subTest(line=line), self.assertRaises(ValueError):
                parse_line(line, 1)


    def test_tc_cleanup_evidence_keeps_only_typed_fields(self):
        self.assertEqual(parse_line("[KernScopeTcCleanup] monotonic_ns=99 remaining=0 status=clean", 123),
                         ("tc_cleanup", 99, {"remaining": 0, "status": "clean"}))
        with self.assertRaises(ValueError):
            parse_line("[KernScopeTcCleanup] monotonic_ns=99 remaining=1 status=clean", 123)


if __name__ == "__main__":
    unittest.main()
