"""Fail-closed validity checks before claiming a comparable live experiment arm."""
import math
import statistics

from worker_logs import STANDARD_PROBES


MEASURED_PHASES = ("idle", "load", "recovery")


def expected_probes(mode, state):
    if mode == "always-on":
        return set(STANDARD_PROBES)
    if state == "NORMAL":
        return set()
    if state == "SUSPECT":
        return set(STANDARD_PROBES[:2])
    if state in ("DIAGNOSTIC", "COOLDOWN", "PROFILING"):
        return set(STANDARD_PROBES)
    raise ValueError("unknown observability state")


def reasons(arm, protocol):
    issues = []
    mode = arm["mode"]
    startup = arm.get("startup") or {}
    expected_startup = {"schema_version": 1, "probe_mode": mode, "stack_profiling_enabled": False,
                        "ebpf_compiled": True, "normal_interval_ms": 1000,
                        "suspect_interval_ms": 1000, "diagnostic_interval_ms": 1000,
                        "profiling_duration_sec": 15, "profiling_sample_hz": 49, "cooldown_sec": 10}
    if startup != expected_startup:
        issues.append("worker_startup_contract_unconfirmed")
    if arm.get("worker_exit_code") != 0 or arm.get("manager_exit_code") != 0:
        issues.append("worker_or_manager_exited_uncleanly")
    if not arm.get("manager_ready"):
        issues.append("manager_readiness_unconfirmed")
    if arm.get("log_parse_errors", 0):
        issues.append("malformed_or_overflowed_worker_log")
    cleanup = arm.get("tc_cleanup", [])
    if (len(cleanup) != 1 or cleanup[0].get("status") != "clean"
            or cleanup[0].get("remaining") != 0 or cleanup[0].get("phase") != "shutdown"):
        issues.append("owned_tc_filter_cleanup_unconfirmed")
    if arm.get("startup_records", 0) != 1:
        issues.append("duplicate_or_missing_startup_record")

    observations = arm["observations"]
    seqs = [row["sample_sequence"] for row in observations]
    if any(a >= b for a, b in zip(seqs, seqs[1:])):
        issues.append("nonmonotonic_worker_sample_sequence")
    observation_by_seq = {row["sample_sequence"]: row for row in observations}
    acks = arm["rpc"]
    if len({row["sample_sequence"] for row in acks}) != len(acks):
        issues.append("duplicate_rpc_outcome")
    for phase in MEASURED_PHASES:
        rows = [row for row in observations if row["phase"] == phase]
        samples = [row for row in arm["samples"] if row["phase"] == phase]
        phase_bounds = arm["phase_boundaries_s"].get(phase)
        phase_duration = protocol["phase_seconds"][phase]
        cadence = protocol["sample_interval_s"]
        if not phase_bounds or len(samples) < 2:
            issues.append(f"{phase}:missing_process_windows")
        else:
            coverage = 0.0
            prior_end = phase_bounds[0]
            for sample in samples:
                end = sample["elapsed_s"]
                measured = sample["window_s"]
                if (not math.isfinite(measured) or not .5 * cadence <= measured <= 2 * cadence
                        or end - measured < max(prior_end, phase_bounds[0]) - .002
                        or end > phase_bounds[1] + .002):
                    issues.append(f"{phase}:invalid_or_overlapping_process_window")
                    break
                prior_end = end
                coverage += measured
            if coverage < .70 * phase_duration:
                issues.append(f"{phase}:insufficient_process_window_coverage")
        minimum_observations = max(2, math.ceil(.70 * phase_duration / cadence))
        if len(rows) < minimum_observations:
            issues.append(f"{phase}:insufficient_worker_observations")
        for row in rows:
            needed = expected_probes(mode, row["state"])
            if (set(row["requested"]) != needed or set(row["attached"]) != needed
                    or set(row["probe_snapshot_ok"]) != needed or row["failed"]
                    or not row["ready"] or not row["snapshot_ok"]):
                issues.append(f"{phase}:probe_attachment_or_snapshot_unconfirmed")
                break
        phase_acks = [rpc for rpc in acks if rpc["phase"] == phase]
        joined = [rpc for rpc in phase_acks if rpc["success"]
                  and rpc["sample_sequence"] in observation_by_seq
                  and observation_by_seq[rpc["sample_sequence"]]["phase"] == phase
                  and rpc["elapsed_s"] >= observation_by_seq[rpc["sample_sequence"]]["elapsed_s"]]
        if len(joined) < minimum_observations or any(not rpc["success"] for rpc in phase_acks):
            issues.append(f"{phase}:insufficient_successful_manager_rpc")
        if phase == "load":
            if (not samples or any(not sample["workload_alive"] for sample in samples)
                    or statistics.median([sample.get("workload_cpu_percent_one_core", 0) for sample in samples]) < 50.0 * protocol["cpu_workers"]):
                issues.append("load:owned_cpu_workload_unconfirmed")
        elif any(sample["workload_alive"] for sample in samples):
            issues.append(f"{phase}:unexpected_load_process")

    if mode == "adaptive":
        idle = [row for row in observations if row["phase"] == "idle"]
        if any(row["state"] != "NORMAL" for row in idle):
            issues.append("adaptive_idle_not_normal")
        loaded = [row for row in observations if row["phase"] == "load"]
        if not any(set(STANDARD_PROBES[:2]) <= set(a["attached"]) and a["attached"] == b["attached"]
                   for a, b in zip(loaded, loaded[1:])):
            issues.append("adaptive_load_did_not_activate_probes")
        recovery = [row for row in observations if row["phase"] == "recovery"]
        if len(recovery) < 2 or any(row["state"] != "NORMAL" or row["attached"] for row in recovery[-2:]):
            issues.append("adaptive_recovery_not_normal")
    if arm.get("workload_exit_codes") != [0] * protocol["cpu_workers"]:
        issues.append("load_children_did_not_finish_cleanly")

    events = [event for event in arm["lifecycle"] if event["phase"] != "shutdown"]
    if any(event.get("mode") != mode or event["probe"] not in STANDARD_PROBES for event in events):
        issues.append("unexpected_probe_lifecycle_event")
    measured_attached = {probe for row in observations if row["phase"] in MEASURED_PHASES for probe in row["attached"]}
    actual_attaches = {event["probe"] for event in events if event["event"] == "attached" and event["error"] == 0}
    if not measured_attached <= actual_attaches:
        issues.append("missing_successful_attach_lifecycle_event")
    measured_events = [event for event in events if event["phase"] in MEASURED_PHASES]
    if any(event["event"] in {"attach_failed", "attach_unavailable"} for event in measured_events):
        issues.append("attach_failure_in_measured_window")
    if mode == "always-on":
        if any(event["event"] == "detached" for event in measured_events):
            issues.append("always_on_detached_during_measurement")
        for probe in STANDARD_PROBES:
            if sum(event["event"] == "attached" and event["probe"] == probe for event in events) != 1:
                issues.append("always_on_attachment_not_retained")
                break
    else:
        detached = {event["probe"] for event in events if event["event"] == "detached" and event["error"] == 0}
        if not measured_attached <= detached:
            issues.append("adaptive_detach_lifecycle_unconfirmed")
    return list(dict.fromkeys(issues))
