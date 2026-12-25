#!/usr/bin/env python3
"""Run a bounded, isolated, same-binary adaptive vs always-on probe A/B."""
from collections import Counter
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import time

from arm_validation import reasons
from cpu_load import CpuLoad
from host_metrics import HostWindowTracker
from owned_process import ManagedProcess
from proc_metrics import delta, snapshot
from protocol import artifact_hashes, base_environment, environment, parse_args, protocol_for, worker_environment
from worker_logs import STANDARD_PROBES


class ArmFailure(RuntimeError):
    """Known experiment limitation; safe to publish its reason code."""


class InterruptedRun(Exception):
    pass


stop_requested = False


def request_stop(_signum, _frame):
    # Signal handlers only set the intent; never raise during child cleanup or
    # while publishing a checkpoint. Wait loops observe this flag explicitly.
    global stop_requested
    stop_requested = True


def check_stop():
    if stop_requested:
        raise InterruptedRun()


def elapsed(origin, now=None):
    return ((time.monotonic_ns() if now is None else now) - origin) / 1e9


def sleep_until(target_ns):
    while True:
        check_stop()
        remaining = (target_ns - time.monotonic_ns()) / 1e9
        if remaining <= 0:
            return
        time.sleep(min(.1, remaining))


def ensure_alive(worker, manager):
    if worker.poll() is not None:
        raise ArmFailure("worker_exited_before_arm_finished")
    if manager.poll() is not None:
        raise ArmFailure("manager_exited_before_arm_finished")


def choose_local_port():
    # Pick an OS-assigned loopback-only endpoint. Manager must itself report
    # matching readiness; the brief bind-to-exec gap cannot confer readiness.
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as reserved:
        reserved.bind(("127.0.0.1", 0))
        return reserved.getsockname()[1]


def manager_ready(process, port, timeout_s=15):
    until = time.monotonic() + timeout_s
    while time.monotonic() < until:
        check_stop()
        if process.poll() is not None:
            raise ArmFailure("manager_exited_during_startup")
        if process.ready.wait(.1):
            try:
                with socket.create_connection(("127.0.0.1", port), timeout=.2):
                    return
            except OSError:
                pass
    raise ArmFailure("manager_readiness_deadline")


def worker_ready(worker, manager, mode, timeout_s=20):
    until = time.monotonic() + timeout_s
    while time.monotonic() < until:
        check_stop()
        ensure_alive(worker, manager)
        records, errors = worker.snapshot()
        if errors:
            raise ArmFailure("worker_log_contract_invalid")
        startup = [row for kind, _, row in records if kind == "startup"]
        if startup and (len(startup) != 1 or startup[0]["probe_mode"] != mode
                        or not startup[0]["ebpf_compiled"] or startup[0]["stack_profiling_enabled"]):
            raise ArmFailure("worker_mode_or_ebpf_contract_unconfirmed")
        obs = {row["sample_sequence"] for kind, _, row in records if kind == "observation"}
        ack = {row["sample_sequence"] for kind, _, row in records if kind == "rpc" and row["success"]}
        if startup and obs & ack:
            return
        time.sleep(.05)
    raise ArmFailure("worker_or_manager_rpc_readiness_deadline")


def phase_for(when_s, boundaries):
    for name in ("warmup", "idle", "load", "recovery"):
        if name in boundaries:
            start, finish = boundaries[name]
            if start <= when_s < finish:
                return name
    if boundaries:
        if when_s >= max(end for _, end in boundaries.values()):
            return "shutdown"
        return "transition"
    return "shutdown"


def add_log_evidence(arm, raw_records, arm_origin):
    # Worker stdout and stderr share one drain thread. Use producer monotonic
    # time, not wall clock or pipe-arrival time, for measured sample/RPC joins.
    for kind, timestamp_ns, row in raw_records:
        relative = elapsed(arm_origin, timestamp_ns)
        if relative < 0:
            arm["log_parse_errors"] += 1
            continue
        if kind == "startup":
            arm["startup_records"] += 1
            arm["startup"] = row
            arm["startup_elapsed_s"] = relative
            continue
        category = {"observation": "observations", "rpc": "rpc", "lifecycle": "lifecycle", "tc_cleanup": "tc_cleanup"}[kind]
        arm[category].append({"phase": phase_for(relative, arm["phase_boundaries_s"]),
                              "elapsed_s": relative, **row})
    for category in ("observations", "rpc", "lifecycle", "tc_cleanup"):
        # Keep wire records time-ordered to support independent sequence joins.
        arm[category].sort(key=lambda row: row["elapsed_s"])


def sample_phase(arm, name, worker, manager, origin, start_ns, end_ns, load=None, cadence_s=1):
    arm["phase_boundaries_s"][name] = [elapsed(origin, start_ns), elapsed(origin, end_ns)]
    sleep_until(start_ns)
    ensure_alive(worker, manager)
    previous = snapshot(worker.pid)
    previous_load = load.counters() if load is not None else []
    host_tracker = HostWindowTracker(origin, start_ns, end_ns, cadence_s)
    cadence_ns = int(cadence_s * 1e9)
    next_ns = start_ns + cadence_ns
    # Exclude boundary-crossing samples and allow a short scheduling guard
    # before the load child exits on its independent monotonic deadline.
    while next_ns <= end_ns - 50_000_000:
        sleep_until(next_ns)
        ensure_alive(worker, manager)
        current = snapshot(worker.pid)
        if current.timestamp_ns >= end_ns - 10_000_000:
            break
        row = {"phase": name, "elapsed_s": elapsed(origin, current.timestamp_ns),
               **delta(previous, current), "workload_alive": load.alive() if load is not None else False,
               "workload_cpu_percent_one_core": 0.0, "workload_windows": [],
               "cpu_delta_ticks": current.cpu_ticks - previous.cpu_ticks, "rss_pages": current.rss_pages}
        if load is not None:
            current_load = load.counters()
            if any(child.timestamp_ns >= end_ns for child in current_load):
                break
            for cpu, a, b in zip(load.cpus, previous_load, current_load):
                metrics = delta(a, b)
                row["workload_windows"].append({"cpu": cpu, "cpu_delta_ticks": b.cpu_ticks - a.cpu_ticks,
                                                "window_s": metrics["window_s"],
                                                "elapsed_s": elapsed(origin, b.timestamp_ns)})
                row["workload_cpu_percent_one_core"] += metrics["cpu_percent_one_core"]
            previous_load = current_load
        # Host context is deliberately supplementary: an unavailable /proc/stat
        # window is explicit and never substitutes for measured Worker CPU/RSS.
        row["host_cpu"] = host_tracker.sample()
        arm["samples"].append(row)
        previous = current
        next_ns += cadence_ns
        # Do not fabricate a set of tiny windows to catch up after a stall.
        while next_ns <= time.monotonic_ns():
            next_ns += cadence_ns
    sleep_until(end_ns)
    ensure_alive(worker, manager)


def blank_arm(pair, mode):
    return {"pair": pair, "mode": mode, "measurement_source": "procfs", "valid": False,
            "invalid_reasons": [], "startup": None, "startup_records": 0, "startup_elapsed_s": None,
            "manager_ready": False, "phase_boundaries_s": {}, "samples": [], "observations": [],
            "lifecycle": [], "rpc": [], "tc_cleanup": [], "log_parse_errors": 0, "worker_exit_code": None,
            "manager_exit_code": None, "workload_exit_codes": [], "arm_elapsed_s": None}


def run_arm(opts, protocol, env, pair, mode):
    arm = blank_arm(pair, mode)
    worker, manager, load = None, None, None
    arm_origin = None
    interrupted = False
    try:
        check_stop()
        port = choose_local_port()
        address = f"127.0.0.1:{port}"
        manager = ManagedProcess([str(opts.manager), address], env=env,
                                 ready_line=f"Monitor Client listening on {address}")
        manager_ready(manager, port)
        arm["manager_ready"] = True
        arm_origin = time.monotonic_ns()
        phase = protocol["phase_seconds"]
        warmup_end = arm_origin + int(phase["warmup"] * 1e9)
        arm["phase_boundaries_s"]["warmup"] = [0.0, elapsed(arm_origin, warmup_end)]
        worker = ManagedProcess([str(opts.worker), address, "1"],
                                env=worker_environment(opts, env, mode))
        worker_ready(worker, manager, mode, timeout_s=max(0, (warmup_end - time.monotonic_ns()) / 1e9))
        sleep_until(warmup_end)
        ensure_alive(worker, manager)
        if mode == "always-on":
            # If none of the warm-up observations demonstrate all three live
            # diagnostic probes, skip the CPU fault rather than compare two
            # equally unavailable configurations.
            records, _ = worker.snapshot()
            if not any(kind == "observation" and set(row["attached"]) == set(STANDARD_PROBES)
                       and set(row["probe_snapshot_ok"]) == set(STANDARD_PROBES)
                       and row["ready"] and row["snapshot_ok"] for kind, _, row in records):
                raise ArmFailure("always_on_warmup_attachments_unconfirmed")

        start = time.monotonic_ns()
        sample_phase(arm, "idle", worker, manager, arm_origin, start, start + int(phase["idle"] * 1e9))
        load = CpuLoad(protocol["load_cpus"], phase["load"], env, setup_s=1.5)
        sample_phase(arm, "load", worker, manager, arm_origin, load.start_ns, load.end_ns, load)
        for child in load.children:
            child.wait(timeout=2)
        arm["workload_exit_codes"] = [child.returncode for child in load.children]
        load.stop()
        load = None
        start = time.monotonic_ns()
        sample_phase(arm, "recovery", worker, manager, arm_origin, start, start + int(phase["recovery"] * 1e9))
    except InterruptedRun:
        interrupted = True
        arm["invalid_reasons"].append("interrupted")
    except ArmFailure as error:
        arm["invalid_reasons"].append(str(error))
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        # Never publish arbitrary exception messages: they may contain local
        # paths, process arguments, or host details.
        arm["invalid_reasons"].append("measurement_error:" + type(error).__name__)
    finally:
        if load is not None:
            try:
                load.stop()
                arm["workload_exit_codes"] = [child.returncode for child in load.children]
            except subprocess.SubprocessError:
                arm["invalid_reasons"].append("load_cleanup_failed")
        # Retain Manager until Worker has drained/closed its sender.
        for name, process in (("worker", worker), ("manager", manager)):
            if process is not None:
                try:
                    arm[name + "_exit_code"] = process.stop()
                except (OSError, subprocess.SubprocessError):
                    arm["invalid_reasons"].append(name + "_cleanup_failed")
        if worker is not None:
            records, arm["log_parse_errors"] = worker.snapshot()
            add_log_evidence(arm, records, arm_origin)
        if arm_origin is not None:
            arm["arm_elapsed_s"] = elapsed(arm_origin)
    if stop_requested and not interrupted:
        interrupted = True
        arm["invalid_reasons"].append("interrupted")
    arm["invalid_reasons"] = list(dict.fromkeys(arm["invalid_reasons"] + reasons(arm, protocol)))
    arm["valid"] = not arm["invalid_reasons"]
    return arm, interrupted


def write_checkpoint(out, data):
    # Only our newly created, private directory is ever updated. Keep an atomic
    # result even when a later arm aborts, and fsync before publishing it.
    tmp = out / "result.json.tmp"
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as stream:
            json.dump(data, stream, ensure_ascii=False, indent=2, allow_nan=False)
            stream.write("\n")
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(tmp, out / "result.json")
    finally:
        if tmp.exists():
            tmp.unlink()


def failure_code_summary(arm):
    # Public CI log is sanitized; when a study is rejected, print only known
    # probe names, failure categories and integer errno counts, never raw
    # host process output or arbitrary exception text.
    counts = Counter()
    for row in arm.get("lifecycle", []):
        if (row.get("probe") in STANDARD_PROBES and
                row.get("event") in ("attach_failed", "attach_unavailable") and
                type(row.get("error")) is int):
            counts[(row["probe"], "attach", row["error"])] += 1
    for row in arm.get("observations", []):
        for probe in STANDARD_PROBES:
            status = row.get("probe_status", {}).get(probe, {})
            if (status.get("requested") is True and status.get("attached") is True and
                    status.get("snapshot_ok") is False and type(status.get("snapshot_error")) is int):
                counts[(probe, "snapshot", status["snapshot_error"])] += 1
    return ",".join(f"{probe}:{kind}:{code}:{count}" for (probe, kind, code), count
                    in sorted(counts.items())[:16]) or "none"


def run_study(opts):
    opts.out.mkdir(mode=0o700, parents=False, exist_ok=False)
    protocol = protocol_for(opts)
    fingerprint, blockers = environment(opts)
    data = {"schema_version": 1, "evidence_kind": "live_worker_probe_ab", "measurement_source": "procfs",
            "protocol": protocol, "environment": fingerprint, "preflight_blockers": blockers,
            "preflight_only": opts.preflight, "complete": False, "arms": []}
    write_checkpoint(opts.out, data)
    if blockers or opts.preflight:
        return 2 if blockers else 0
    base = base_environment()
    original_artifacts = {name: fingerprint[name] for name in ("worker_sha256", "manager_sha256", "bpf_sha256")}
    for pair, order in enumerate(protocol["order"], start=1):
        for mode in order:
            if stop_requested:
                return 130
            hashes, missing = artifact_hashes(opts)
            if missing or hashes != original_artifacts:
                data["preflight_blockers"].append("binary_or_bpf_artifacts_changed_before_arm")
                write_checkpoint(opts.out, data)
                return 2
            before_hashes = hashes
            arm, interrupted = run_arm(opts, protocol, base, pair, mode)
            hashes, missing = artifact_hashes(opts)
            arm["artifact_hashes_before"] = before_hashes
            arm["artifact_hashes_after"] = hashes
            if missing or hashes != original_artifacts:
                arm["valid"] = False
                arm["invalid_reasons"].append("binary_or_bpf_artifacts_changed_during_arm")
                data["preflight_blockers"].append("binary_or_bpf_artifacts_changed_during_arm")
            if "owned_tc_filter_cleanup_unconfirmed" in arm["invalid_reasons"]:
                data["preflight_blockers"].append("owned_tc_cleanup_not_proven_after_arm")
            data["arms"].append(arm)
            write_checkpoint(opts.out, data)
            print(f"pair={pair} mode={mode} valid={int(arm['valid'])} "
                  f"reasons={','.join(arm['invalid_reasons'])} "
                  f"failure_codes={failure_code_summary(arm)}", flush=True)
            if interrupted or stop_requested or data["preflight_blockers"]:
                return 130 if interrupted or stop_requested else 2
    data["complete"] = True
    write_checkpoint(opts.out, data)
    return 0 if all(arm["valid"] for arm in data["arms"]) else 3


def main(argv=None):
    global stop_requested
    opts = parse_args(argv)
    stop_requested = False
    for signum in (signal.SIGINT, signal.SIGTERM):
        signal.signal(signum, request_stop)
    try:
        return run_study(opts)
    except InterruptedRun:
        return 130
    except FileExistsError:
        print("Refusing to overwrite an existing evidence directory.", flush=True)
        return 2
    except OSError:
        print("Unable to create or write the private evidence directory.", flush=True)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
