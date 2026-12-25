#!/usr/bin/env python3
"""Independent verifier and paired report for the live Worker probe experiment.

This module deliberately consumes the emitted raw measurements, never the
runner's summary. A validated run is evidence for this host/build, not a
production or cross-host performance guarantee.
"""
import argparse
import json
import math
import os
import random
import re
import statistics
import sys
import tempfile
from pathlib import Path

from report_host import host_context, paired_context, summarize_context_pairs

MODES = ("adaptive", "always-on")
PHASES = ("warmup", "idle", "load", "recovery")
MEASURED_PHASES = PHASES[1:]
PROBES = frozenset({"TCP", "BLOCK_IO", "SCHEDULER"})
ALL_PROBES = PROBES | {"ONCPU", "OFFCPU"}
STATES = frozenset({"NORMAL", "SUSPECT", "DIAGNOSTIC", "PROFILING", "COOLDOWN"})
BPF_OBJECTS = (
    "tcp_diag.bpf.o", "block_io_diag.bpf.o", "sched_diag.bpf.o",
)


class EvidenceError(ValueError):
    """Malformed, contradictory or unsupported evidence."""


def require(condition, reason):
    if not condition:
        raise EvidenceError(reason)


def obj(value, where):
    require(isinstance(value, dict), f"{where}: expected object")
    return value


def arr(value, where):
    require(isinstance(value, list), f"{where}: expected array")
    return value


def string(value, where):
    require(isinstance(value, str) and bool(value), f"{where}: expected text")
    return value


def boolean(value, where):
    require(type(value) is bool, f"{where}: expected boolean")
    return value


def number(value, where, minimum=0):
    require(type(value) in (int, float) and math.isfinite(value) and value >= minimum,
            f"{where}: expected finite number >= {minimum}")
    return float(value)


def integer(value, where, minimum=0):
    require(type(value) is int and value >= minimum,
            f"{where}: expected integer >= {minimum}")
    return value


def get(record, key, where):
    require(key in record, f"{where}.{key}: missing")
    return record[key]


def reject_duplicate_keys(pairs):
    result = {}
    for key, value in pairs:
        require(key not in result, f"duplicate JSON key: {key}")
        result[key] = value
    return result


def reject_non_finite(value):
    raise EvidenceError(f"non-finite JSON constant: {value}")


def load_evidence(path):
    with Path(path).open(encoding="utf-8") as source:
        try:
            return json.load(source, object_pairs_hook=reject_duplicate_keys,
                             parse_constant=reject_non_finite)
        except (json.JSONDecodeError, UnicodeError) as error:
            raise EvidenceError(f"invalid JSON: {error}") from error


def validate_protocol(protocol):
    where = "protocol"
    obj(protocol, where)
    pairs = integer(get(protocol, "pairs", where), "protocol.pairs", 1)
    seed = integer(get(protocol, "seed", where), "protocol.seed")
    require(2 <= pairs <= 6 and seed <= 2**31-1, "protocol outside bounded trial configuration")
    durations = obj(get(protocol, "phase_seconds", where), "protocol.phase_seconds")
    require(set(durations) == set(PHASES), "protocol.phase_seconds: phase set")
    for phase in PHASES:
        number(durations[phase], f"protocol.phase_seconds.{phase}", 1)
    cadence = number(get(protocol, "sample_interval_s", where),
                     "protocol.sample_interval_s", 0.05)
    require(cadence == 1, "unexpected registered sampling cadence")
    require(cadence < min(durations.values()), "sampling cadence exceeds phase duration")
    ranges = {"warmup": (5, 45), "idle": (5, 120), "load": (8, 120), "recovery": (15, 120)}
    for phase, (low, high) in ranges.items():
        require(type(durations[phase]) is int and low <= durations[phase] <= high,
                f"{phase}: duration outside registered bounds")
    require(2*pairs*(sum(durations.values())+70) <= 2400, "study exceeds safety duration bound")
    workers = integer(get(protocol, "cpu_workers", where), "protocol.cpu_workers", 1)
    cpus = arr(get(protocol, "load_cpus", where), f"{where}.load_cpus")
    require(workers <= 4 and len(cpus) == workers and
            all(type(cpu) is int and cpu >= 0 for cpu in cpus) and len(set(cpus)) == len(cpus),
            "invalid dedicated load CPU assignment")
    for key, expected in (("cooldown_sec", 10), ("minimum_load_cpu_percent_per_worker", 50),
                          ("maximum_paired_load_cpu_difference_per_worker", 20)):
        require(type(get(protocol, key, where)) is int and protocol[key] == expected,
                f"{where}.{key}: changed registered control")
    order = arr(get(protocol, "order", where), "protocol.order")
    require(len(order) == pairs, "protocol.order: pair count differs")
    first = random.Random(seed).choice(MODES)
    second = MODES[1] if first == MODES[0] else MODES[0]
    for index, pair in enumerate(order, 1):
        expected_order = [first, second] if index % 2 else [second, first]
        require(pair == expected_order, f"protocol.order[{index}]: seed/order disagreement")
    return protocol


def digest(value, where):
    require(isinstance(value, str) and re.fullmatch(r"[0-9a-f]{64}", value),
            f"{where}: expected lowercase SHA-256")
    return value


def validate_environment(environment, allow_missing=False):
    where = "environment"
    obj(environment, where)
    for key in ("kernel", "arch"):
        string(get(environment, key, where), f"{where}.{key}")
    for key in ("logical_cpus", "affinity_cpus", "clock_ticks", "page_size"):
        integer(get(environment, key, where), f"{where}.{key}", 1)
    require(environment["affinity_cpus"] <= environment["logical_cpus"],
            "CPU affinity exceeds logical CPU count")
    for key in ("worker_sha256", "manager_sha256"):
        value = get(environment, key, where)
        if not (allow_missing and value is None):
            digest(value, f"{where}.{key}")
    revision = environment.get("source_revision_declared")
    require(revision is None or isinstance(revision, str) and
            re.fullmatch(r"[0-9a-f]{40}", revision), "invalid declared source revision")
    hashes = obj(get(environment, "bpf_sha256", where), f"{where}.bpf_sha256")
    for name, value in hashes.items():
        if not (allow_missing and value is None):
            digest(value, f"{where}.bpf_sha256.{name}")
    return environment


def validate_header(evidence):
    where = "evidence"
    obj(evidence, where)
    require(type(evidence.get("schema_version")) is int and evidence["schema_version"] == 1,
            "unsupported schema_version")
    require(evidence.get("evidence_kind") == "live_worker_probe_ab",
            "report accepts only the live Worker probe A/B schema")
    require(evidence.get("measurement_source") == "procfs", "not procfs evidence")
    validate_protocol(get(evidence, "protocol", where))
    complete = boolean(get(evidence, "complete", where), f"{where}.complete")
    arms = arr(get(evidence, "arms", where), f"{where}.arms")
    preflight = boolean(evidence.get("preflight_only", False), f"{where}.preflight_only")
    blockers = arr(evidence.get("preflight_blockers", []), f"{where}.preflight_blockers")
    for reason in blockers:
        string(reason, f"{where}.preflight_blockers")
    require(not preflight or (not complete and not arms), "preflight cannot contain live arms")
    require(not blockers or not complete, "study marked complete despite preflight blockers")
    validate_environment(get(evidence, "environment", where),
                         allow_missing=not arms and (preflight or bool(blockers)))
    require(evidence["protocol"]["cpu_workers"] <= evidence["environment"]["affinity_cpus"],
            "workload workers exceed available affinity CPUs")
    return evidence


def validate_arm_order(evidence):
    """Reject duplicate/unplanned arms; incomplete runs must be a plan prefix."""
    planned = [(index, mode)
               for index, pair in enumerate(evidence["protocol"]["order"], 1)
               for mode in pair]
    actual = []
    for index, arm in enumerate(evidence["arms"]):
        where = f"arms[{index}]"
        obj(arm, where)
        pair = integer(get(arm, "pair", where), f"{where}.pair", 1)
        mode = get(arm, "mode", where)
        require(mode in MODES, f"{where}.mode: unknown mode")
        actual.append((pair, mode))
        boolean(get(arm, "valid", where), f"{where}.valid")
        reasons = arr(get(arm, "invalid_reasons", where), f"{where}.invalid_reasons")
        for reason in reasons:
            string(reason, f"{where}.invalid_reasons")
        require(not (arm["valid"] and reasons), f"{where}: contradictory validity")
    require(actual == planned[:len(actual)],
            "arms: duplicate, missing-before-later, or unexpected execution order")
    if evidence["complete"]:
        require(actual == planned, "complete study missing planned arms")
    return actual


def phase_boundaries(arm, protocol):
    boundaries = obj(get(arm, "phase_boundaries_s", "arm"), "phase_boundaries_s")
    require(set(boundaries) == set(PHASES), "missing or unexpected phase boundary")
    previous_end = 0.0
    cadence = protocol["sample_interval_s"]
    for phase in PHASES:
        values = arr(boundaries[phase], f"boundaries.{phase}")
        require(len(values) == 2, f"{phase}: expected [start,end]")
        start, end = [number(value, f"{phase} boundary") for value in values]
        require(start >= previous_end - 0.001, f"{phase}: overlaps previous phase")
        require(end > start, f"{phase}: zero or negative duration")
        configured = protocol["phase_seconds"][phase]
        # One sampling cadence of scheduling tolerance, but never accept a
        # window shorter than 80% of the preregistered phase.
        require(end-start >= max(configured * .8, configured - cadence),
                f"{phase}: too short")
        require(end-start <= configured + 2*cadence, f"{phase}: too long")
        require(start-previous_end <= 2*cadence,
                f"{phase}: unaccounted gap before phase")
        previous_end = end
    return boundaries


def sample_rows(arm, protocol, environment, boundaries):
    rows = arr(get(arm, "samples", "arm"), "samples")
    by_phase = {phase: [] for phase in MEASURED_PHASES}
    last_time = -1.0
    last_end = {phase: boundaries[phase][0] for phase in MEASURED_PHASES}
    cadence = protocol["sample_interval_s"]
    # The Worker can run on at most the available logical CPUs; allow small
    # quantization from process tick granularity and wall-time skew.
    quantum = environment["clock_ticks"]
    for index, row in enumerate(rows):
        where = f"samples[{index}]"
        obj(row, where)
        phase = string(get(row, "phase", where), f"{where}.phase")
        require(phase in by_phase, f"{where}: unmeasured phase")
        elapsed = number(get(row, "elapsed_s", where), f"{where}.elapsed_s")
        duration = number(get(row, "window_s", where), f"{where}.window_s", 0.001)
        cpu = number(get(row, "cpu_percent_one_core", where), f"{where}.cpu_percent_one_core")
        rss = number(get(row, "rss_mib", where), f"{where}.rss_mib")
        ticks = integer(get(row, "cpu_delta_ticks", where), f"{where}.cpu_delta_ticks")
        pages = integer(get(row, "rss_pages", where), f"{where}.rss_pages")
        recorded_cpu = 100 * ticks / environment["clock_ticks"] / duration
        recorded_rss = pages * environment["page_size"] / (1024*1024)
        require(math.isclose(cpu, recorded_cpu, rel_tol=1e-7, abs_tol=1e-7),
                f"{where}: CPU rate disagrees with raw process ticks")
        require(math.isclose(rss, recorded_rss, rel_tol=1e-7, abs_tol=1e-7),
                f"{where}: RSS disagrees with raw resident pages")
        workload_cpu = number(get(row, "workload_cpu_percent_one_core", where),
                              f"{where}.workload_cpu_percent_one_core")
        start, end = boundaries[phase]
        child_windows = arr(get(row, "workload_windows", where), f"{where}.workload_windows")
        require(len(child_windows) == (protocol["cpu_workers"] if phase == "load" else 0),
                f"{where}: wrong count of measured workload children")
        actual_load = 0.0
        for child in child_windows:
            obj(child, f"{where}.workload_window")
            raw_ticks = integer(get(child, "cpu_delta_ticks", where), f"{where}.child_ticks")
            child_duration = number(get(child, "window_s", where), f"{where}.child_window", 0.001)
            require(.5*cadence <= child_duration <= 2*cadence, f"{where}: irregular child window")
            child_cpu = integer(get(child, "cpu", where), f"{where}.child_cpu")
            child_end = number(get(child, "elapsed_s", where), f"{where}.child_elapsed_s")
            require(child_cpu in protocol["load_cpus"] and
                    start-.002 <= child_end-child_duration <= child_end <= end+.002,
                    f"{where}: child CPU/window outside registered exposure")
            actual_load += 100*raw_ticks/environment["clock_ticks"]/child_duration
        require(not child_windows or {child["cpu"] for child in child_windows} == set(protocol["load_cpus"]),
                f"{where}: duplicated or missing measured CPU")
        require(math.isclose(workload_cpu, actual_load, rel_tol=1e-7, abs_tol=1e-7),
                f"{where}: workload CPU disagrees with raw child ticks")
        alive = boolean(get(row, "workload_alive", where), f"{where}.workload_alive")
        require(alive == (phase == "load"), f"{where}: unexpected workload state")
        require(elapsed > last_time, f"{where}: nonmonotonic sample time")
        start, end = boundaries[phase]
        # A measurement must be wholly inside its labelled phase. It is not
        # legitimate to use a phase-crossing interval as an idle sample.
        require(start - 0.002 <= elapsed-duration <= elapsed <= end + 0.002,
                f"{where}: sample straddles phase boundary")
        require(elapsed-duration >= last_end[phase]-0.002, f"{where}: overlapping windows")
        require(.5*cadence <= duration <= 2*cadence, f"{where}: irregular sampling window")
        maximum_cpu = 100 * environment["affinity_cpus"] + 200 / quantum / duration
        require(cpu <= maximum_cpu and workload_cpu <= maximum_cpu,
                f"{where}: impossible CPU percentage")
        by_phase[phase].append(row)
        last_time, last_end[phase] = elapsed, elapsed
    for phase, phase_rows in by_phase.items():
        require(len(phase_rows) >= 2, f"{phase}: insufficient complete samples")
        coverage = sum(row["window_s"] for row in phase_rows)
        actual_duration = boundaries[phase][1] - boundaries[phase][0]
        require(coverage >= .7*actual_duration, f"{phase}: insufficient measured coverage")
    return by_phase


def expected_probes(mode, state):
    if mode == "always-on":
        return PROBES
    if state == "NORMAL":
        return frozenset()
    if state == "SUSPECT":
        return frozenset({"TCP", "BLOCK_IO"})
    return PROBES


def probe_set(value, where):
    names = arr(value, where)
    require(all(isinstance(name, str) and name in PROBES for name in names),
            f"{where}: unknown or stack probe")
    require(len(names) == len(set(names)), f"{where}: duplicate probe")
    return frozenset(names)


def validate_startup(arm):
    startup = obj(get(arm, "startup", "arm"), "arm.startup")
    require(type(startup.get("schema_version")) is int and startup["schema_version"] == 1,
            "unsupported Worker experiment log schema")
    require(get(startup, "probe_mode", "startup") == arm["mode"],
            "Worker startup probe_mode disagrees with planned mode")
    require(boolean(get(startup, "ebpf_compiled", "startup"), "startup.ebpf_compiled"),
            "Worker compiled without eBPF")
    require(not boolean(get(startup, "stack_profiling_enabled", "startup"),
                        "startup.stack_profiling_enabled"),
            "stack profiling must be disabled in both comparison arms")
    intervals = [integer(get(startup, key, "startup"), f"startup.{key}", 1000)
                 for key in ("normal_interval_ms", "suspect_interval_ms",
                             "diagnostic_interval_ms")]
    # Probe mode must be the isolated variable, not changes in sample frequency.
    require(intervals == [1000]*3, "Worker sampling cadence differs from registered control")
    other = [integer(get(startup, key, "startup"), f"startup.{key}", 1)
             for key in ("profiling_duration_sec", "profiling_sample_hz", "cooldown_sec")]
    require(other == [15, 49, 10], "Worker timing differs from registered control")
    return tuple(intervals)


def minimum_observations(boundaries, phase):
    # Registered cadence is one second. Avoid floating-point ceil inflation
    # when monotonic boundary subtraction lands just above a whole number.
    start, end = boundaries[phase]
    return max(2, math.ceil(.70 * (end-start) - 1e-6))


def validate_observations(arm, boundaries):
    observations = arr(get(arm, "observations", "arm"), "observations")
    by_phase = {phase: [] for phase in PHASES}
    previous_time, previous_sequence = -1.0, -1
    for index, observation in enumerate(observations):
        where = f"observations[{index}]"
        obj(observation, where)
        phase = string(get(observation, "phase", where), f"{where}.phase")
        require(phase in PHASES or phase in ("transition", "shutdown"), f"{where}: invalid phase")
        elapsed = number(get(observation, "elapsed_s", where), f"{where}.elapsed_s")
        sequence = integer(get(observation, "sample_sequence", where),
                           f"{where}.sample_sequence")
        require(elapsed > previous_time and sequence > previous_sequence,
                f"{where}: nonmonotonic sample timestamp or sequence")
        previous_time, previous_sequence = elapsed, sequence
        state = string(get(observation, "state", where), f"{where}.state")
        require(state in STATES, f"{where}: unknown state")
        requested, attached, failed, snapshot = [
            probe_set(get(observation, key, where), f"{where}.{key}")
            for key in ("requested", "attached", "failed", "probe_snapshot_ok")]
        ready = boolean(get(observation, "ready", where), f"{where}.ready")
        snapshot_ok = boolean(get(observation, "snapshot_ok", where),
                              f"{where}.snapshot_ok")
        detailed = obj(get(observation, "probe_status", where), f"{where}.probe_status")
        require(set(detailed) == ALL_PROBES, f"{where}: missing detailed probe statuses")
        for probe, raw in detailed.items():
            obj(raw, f"{where}.{probe}")
            for key, summary in (("requested", requested), ("attached", attached)):
                require(boolean(get(raw, key, where), f"{where}.{probe}.{key}") == (probe in summary),
                        f"{where}: detailed {probe} {key} disagrees with summary")
            available = boolean(get(raw, "available", where), f"{where}.{probe}.available")
            read_ok = boolean(get(raw, "snapshot_ok", where), f"{where}.{probe}.snapshot_ok")
            retry = integer(get(raw, "retry_count", where), f"{where}.{probe}.retry_count")
            attach_error = get(raw, "attach_error", where)
            snapshot_error = get(raw, "snapshot_error", where)
            require(type(attach_error) is int and type(snapshot_error) is int,
                    f"{where}: invalid error code")
            require(probe not in attached or available and attach_error == 0 and retry == 0,
                    f"{where}: attached probe has contradictory error/retry status")
            require((probe in snapshot) == (probe in attached and read_ok)
                    and (not read_ok or snapshot_error == 0),
                    f"{where}: detailed snapshot status contradicts summary")
        require(attached <= requested and snapshot <= attached and
                failed == requested-attached, f"{where}: contradictory probe status")
        require(ready == (attached == requested), f"{where}: misleading ready flag")
        require(snapshot_ok == (snapshot == requested), f"{where}: misleading snapshot flag")
        if phase in ("transition", "shutdown"):
            validate_phase_time(phase, elapsed, boundaries, where)
            continue
        validate_phase_time(phase, elapsed, boundaries, where)
        require(requested == expected_probes(arm["mode"], state),
                f"{where}: wrong probe set for mode/state")
        by_phase[phase].append(observation)
        if phase in MEASURED_PHASES:
            require(ready and snapshot_ok, f"{where}: diagnostic probes unavailable")
    for phase in MEASURED_PHASES:
        require(len(by_phase[phase]) >= minimum_observations(boundaries, phase),
                f"{phase}: insufficient live Worker observation coverage")
    if arm["mode"] == "adaptive":
        idle = by_phase["idle"]
        require(all(row["state"] == "NORMAL" and not row["requested"] for row in idle),
                "adaptive arm did not have a quiet baseline")
        load = by_phase["load"]
        require(any(set(left["attached"]) >= {"TCP", "BLOCK_IO"} and
                    set(right["attached"]) >= {"TCP", "BLOCK_IO"}
                    for left, right in zip(load, load[1:])),
                "load never sustained adaptive probe activation")
        require(all(row["state"] == "NORMAL" and not row["requested"]
                    for row in by_phase["recovery"][-2:]),
                "adaptive probes did not return to NORMAL during recovery")
    return by_phase


def validate_rpc(arm, boundaries, observations=None):
    records = arr(get(arm, "rpc", "arm"), "rpc")
    latest, sequences = -1.0, set()
    observed_sequences = None if observations is None else {
        row["sample_sequence"]: row for row in observations}
    phase_joins = {phase: 0 for phase in MEASURED_PHASES}
    for phase in MEASURED_PHASES:
        require(sum(isinstance(row, dict) and row.get("phase") == phase
                    and row.get("success") is True for row in records) >= minimum_observations(boundaries, phase),
                f"{phase}: insufficient successful live RPC coverage")
    for index, row in enumerate(records):
        where = f"rpc[{index}]"
        obj(row, where)
        elapsed = number(get(row, "elapsed_s", where), f"{where}.elapsed_s")
        sequence = integer(get(row, "sample_sequence", where), f"{where}.sample_sequence")
        phase = string(get(row, "phase", where), f"{where}.phase")
        require(phase in PHASES or phase in ("transition", "shutdown"), f"{where}: invalid phase")
        success = boolean(get(row, "success", where), f"{where}.success")
        code = integer(get(row, "grpc_code", where), f"{where}.grpc_code")
        retry = integer(get(row, "retry_count", where), f"{where}.retry_count")
        integer(get(row, "rpc_total_us", where), f"{where}.rpc_total_us")
        require(code <= 16 and retry <= 3 and success == (code == 0),
                f"{where}: gRPC outcome contradicts terminal status")
        require(elapsed >= latest, f"{where}: nonmonotonic RPC observation time")
        latest = elapsed
        if success:
            require(sequence not in sequences, f"{where}: duplicate successful sequence")
            require(observed_sequences is None or sequence in observed_sequences,
                    f"{where}: RPC success without matching Worker observation")
            if observed_sequences is not None:
                matching = observed_sequences[sequence]
                require(elapsed >= matching["elapsed_s"], f"{where}: RPC precedes sample")
                if phase in MEASURED_PHASES and matching["phase"] == phase:
                    phase_joins[phase] += 1
            sequences.add(sequence)
        elif phase in MEASURED_PHASES:
            raise EvidenceError(f"{where}: terminal RPC failure in a measured phase")
        validate_phase_time(phase, elapsed, boundaries, where)
    if observed_sequences is not None:
        for phase, count in phase_joins.items():
            require(count >= minimum_observations(boundaries, phase),
                    f"{phase}: insufficient same-phase acknowledged observation coverage")
    return len(sequences)


def validate_phase_time(phase, elapsed, boundaries, where):
    tolerance = .002
    if phase == "shutdown":
        require(elapsed >= boundaries["recovery"][1]-tolerance,
                f"{where}: premature shutdown")
    elif phase == "transition":
        valid = any(boundaries[previous][1]-tolerance <= elapsed <= boundaries[nxt][0]+tolerance
                    for previous, nxt in zip(PHASES, PHASES[1:]))
        require(valid, f"{where}: transition event inside a measured phase")
    else:
        start, end = boundaries[phase]
        require(start-tolerance <= elapsed <= end+tolerance, f"{where}: mislabeled phase")


def validate_lifecycle(arm, boundaries):
    events = arr(get(arm, "lifecycle", "arm"), "lifecycle")
    require(bool(events), "missing actual attachment lifecycle")
    active = set()
    timeline = []
    counts = {probe: {"attached": 0, "detached": 0, "attach_failures": 0}
              for probe in sorted(PROBES)}
    previous = -1.0
    for index, row in enumerate(events):
        where = f"lifecycle[{index}]"
        obj(row, where)
        require(get(row, "mode", where) == arm["mode"], f"{where}: lifecycle mode mismatch")
        probe = string(get(row, "probe", where), f"{where}.probe")
        require(probe in PROBES, f"{where}: unknown/stack probe in standard comparison")
        elapsed = number(get(row, "elapsed_s", where), f"{where}.elapsed_s")
        phase = string(get(row, "phase", where), f"{where}.phase")
        require(phase in PHASES or phase in ("transition", "shutdown"),
                f"{where}: unknown phase")
        validate_phase_time(phase, elapsed, boundaries, where)
        require(elapsed >= previous, f"{where}: nonmonotonic event time")
        previous = elapsed
        event = get(row, "event", where)
        error = get(row, "error", where)
        require(type(error) is int, f"{where}: noninteger errno")
        if event == "attached":
            require(probe not in active and error == 0, f"{where}: double attach or errno")
            active.add(probe)
            counts[probe]["attached"] += 1
        elif event == "detached":
            require(probe in active and error == 0, f"{where}: detached unknown link")
            active.remove(probe)
            counts[probe]["detached"] += 1
        elif event in ("attach_failed", "attach_unavailable"):
            require(probe not in active and error != 0, f"{where}: invalid attach failure")
            counts[probe]["attach_failures"] += 1
        else:
            raise EvidenceError(f"{where}: unknown lifecycle event")
        timeline.append((elapsed, frozenset(active)))
    require(not active, "probe links still active at graceful shutdown")
    if arm["mode"] == "always-on":
        require(all(row["attached"] == 1 and row["detached"] == 1
                    for row in counts.values()),
                "always-on recreated a link during the arm")
    active_now = frozenset()
    cursor = 0
    # Lifecycle timestamps describe what was active at each post-snapshot log,
    # rather than merely counting textual 'attached' messages.
    for row in arm["observations"]:
        elapsed = row["elapsed_s"]
        while cursor < len(timeline) and timeline[cursor][0] <= elapsed:
            active_now = timeline[cursor][1]
            cursor += 1
        require(active_now == frozenset(row["attached"]),
                f"sample {row['sample_sequence']}: lifecycle and snapshot disagree")
    return counts


def weighted_average(rows, metric):
    total = sum(row["window_s"] for row in rows)
    return sum(row[metric] * row["window_s"] for row in rows) / total


def percentile95(values):
    """Nearest rank, no interpolation; report per arm, not pooled windows."""
    ordered = sorted(values)
    return ordered[math.ceil(.95 * len(ordered)) - 1]


def active_probe_seconds(arm, phase, boundaries):
    begin, end = boundaries[phase]
    starts = {}
    seconds = {probe: 0.0 for probe in sorted(PROBES)}
    for event in arm["lifecycle"]:
        probe, elapsed = event["probe"], event["elapsed_s"]
        if event["event"] == "attached":
            starts[probe] = elapsed
        elif event["event"] == "detached":
            since = starts.pop(probe)
            seconds[probe] += max(0.0, min(end, elapsed) - max(begin, since))
    return seconds


def arm_metrics(arm, samples, boundaries):
    data = {}
    for phase, rows in samples.items():
        seconds = active_probe_seconds(arm, phase, boundaries)
        duration = boundaries[phase][1] - boundaries[phase][0]
        data[phase] = {
            "samples": len(rows), "covered_seconds": sum(row["window_s"] for row in rows),
            "phase_seconds": duration,
            "worker_cpu_mean_one_core_pct": weighted_average(rows, "cpu_percent_one_core"),
            "worker_cpu_p95_one_core_pct": percentile95([row["cpu_percent_one_core"] for row in rows]),
            "rss_mean_mib": statistics.mean(row["rss_mib"] for row in rows),
            "rss_p95_mib": percentile95([row["rss_mib"] for row in rows]),
            "workload_cpu_mean_one_core_pct": weighted_average(rows, "workload_cpu_percent_one_core"),
            "active_probe_seconds": seconds,
            "active_probe_fraction": sum(seconds.values()) / (len(PROBES)*duration),
        }
    return data


def evaluate_arm(arm, evidence):
    result = {"pair": arm["pair"], "mode": arm["mode"],
              "runner_valid": arm["valid"], "accepted": False,
              "reasons": list(arm["invalid_reasons"])}
    if not arm["valid"]:
        if not result["reasons"]:
            result["reasons"].append("runner marked arm invalid without reason")
        return result
    try:
        require(arm.get("measurement_source") == "procfs", "arm lacks procfs evidence")
        require(type(arm.get("worker_exit_code")) is int and arm["worker_exit_code"] == 0
                and type(arm.get("manager_exit_code")) is int and arm["manager_exit_code"] == 0,
                "Worker/Manager did not shut down cleanly")
        env = evidence["environment"]
        fingerprints = {key: env[key] for key in ("worker_sha256", "manager_sha256", "bpf_sha256")}
        require(arm.get("artifact_hashes_before") == fingerprints and
                arm.get("artifact_hashes_after") == fingerprints,
                "per-arm binary/BPF fingerprints differ from registered artifacts")
        require(set(BPF_OBJECTS) <= set(env["bpf_sha256"]),
                "standard BPF object fingerprints missing")
        require(arm.get("startup_records") == 1 and arm.get("manager_ready") is True
                and type(arm.get("log_parse_errors")) is int and arm["log_parse_errors"] == 0,
                "missing readiness, duplicate startup, or malformed Worker records")
        require(arm.get("workload_exit_codes") == [0]*evidence["protocol"]["cpu_workers"],
                "workload children did not exit cleanly")
        startup = validate_startup(arm)
        boundaries = phase_boundaries(arm, evidence["protocol"])
        samples = sample_rows(arm, evidence["protocol"], env, boundaries)
        observations = validate_observations(arm, boundaries)
        stats = validate_lifecycle(arm, boundaries)
        cleanup = arr(get(arm, "tc_cleanup", "arm"), "tc_cleanup")
        require(len(cleanup) == 1, "exact TC cleanup unconfirmed")
        event = obj(cleanup[0], "tc_cleanup[0]")
        require(event.get("phase") == "shutdown" and event.get("status") == "clean"
                and type(event.get("remaining")) is int and event["remaining"] == 0,
                "owned TC filters not clean at shutdown")
        validate_phase_time("shutdown", number(get(event, "elapsed_s", "tc_cleanup"),
                                               "tc_cleanup.elapsed_s"), boundaries, "tc_cleanup")
        rpc_count = validate_rpc(arm, boundaries, arm["observations"])
        metrics = arm_metrics(arm, samples, boundaries)
        # The workload children must actually receive CPU service. A nominal
        # 'stress running' flag alone cannot prove a usable exposure.
        workers = evidence["protocol"]["cpu_workers"]
        require(metrics["load"]["workload_cpu_mean_one_core_pct"] >= 50 * workers,
                "insufficient verified CPU load exposure (<50% one-core per worker)")
    except EvidenceError as error:
        result["reasons"].append(f"independent verifier: {error}")
        return result
    observed_by_sequence = {row["sample_sequence"]: row for row in arm["observations"]}
    same_phase_acks = {phase: sum(row["success"] and row["phase"] == phase and
                                observed_by_sequence[row["sample_sequence"]]["phase"] == phase
                                for row in arm["rpc"])
                       for phase in MEASURED_PHASES}
    result.update(accepted=True, startup_intervals_ms=list(startup), metrics=metrics,
                  host_context=host_context(arm, env, evidence["protocol"]),
                  same_phase_rpc_counts=same_phase_acks,
                  lifecycle=stats, successful_rpc_sequences=rpc_count,
                  observed_samples={phase: len(rows) for phase, rows in observations.items()})
    return result


PAIR_METRICS = ("worker_cpu_mean_one_core_pct", "worker_cpu_p95_one_core_pct",
                "rss_mean_mib", "rss_p95_mib", "active_probe_fraction",
                "workload_cpu_mean_one_core_pct")


def paired_results(evidence, evaluated):
    pairs = []
    for pair in range(1, evidence["protocol"]["pairs"] + 1):
        members = {arm["mode"]: arm for arm in evaluated if arm["pair"] == pair}
        item = {"pair": pair, "accepted": False, "reasons": []}
        for mode in MODES:
            if mode not in members:
                item["reasons"].append(f"{mode}: missing")
            elif not members[mode]["accepted"]:
                item["reasons"].extend(f"{mode}: {reason}" for reason in members[mode]["reasons"])
        if not item["reasons"]:
            adaptive, always = [members[mode] for mode in MODES]
            for phase in MEASURED_PHASES:
                max_difference = math.ceil(.20*evidence["protocol"]["phase_seconds"][phase])
                for field in ("observed_samples", "same_phase_rpc_counts"):
                    if abs(adaptive[field][phase] - always[field][phase]) > max_difference:
                        item["reasons"].append(f"{phase}: unequal {field} coverage between modes")
            if adaptive["startup_intervals_ms"] != always["startup_intervals_ms"]:
                item["reasons"].append("Worker sampling intervals differ between arms")
            load_a, load_b = [arm["metrics"]["load"]["workload_cpu_mean_one_core_pct"]
                              for arm in (adaptive, always)]
            if abs(load_a - load_b) > 20*evidence["protocol"]["cpu_workers"]:
                item["reasons"].append("load CPU exposure imbalance >20 percentage points per worker")
            if not item["reasons"]:
                item["accepted"] = True
                item["host_context"] = paired_context(adaptive["host_context"], always["host_context"])
                item["adaptive_minus_always_on"] = {
                    phase: {metric: adaptive["metrics"][phase][metric] -
                            always["metrics"][phase][metric] for metric in PAIR_METRICS}
                    for phase in MEASURED_PHASES}
        pairs.append(item)
    return pairs


def summarize_pairs(pairs):
    accepted = [item for item in pairs if item["accepted"]]
    summary = {}
    if not accepted:
        return summary
    for phase in MEASURED_PHASES:
        summary[phase] = {}
        for metric in PAIR_METRICS:
            deltas = [item["adaptive_minus_always_on"][phase][metric] for item in accepted]
            summary[phase][metric] = {
                "paired_deltas": deltas, "median": statistics.median(deltas),
                "min": min(deltas), "max": max(deltas),
                "negative_pairs": sum(delta < 0 for delta in deltas),
            }
    return summary


def verify_and_summarize(evidence):
    validate_header(evidence)
    validate_arm_order(evidence)
    evaluated = [evaluate_arm(arm, evidence) for arm in evidence["arms"]]
    blockers = evidence.get("preflight_blockers", [])
    if blockers:
        for item in evaluated:
            item["accepted"] = False
            item["reasons"].append("artifact/preflight integrity failed during study")
    pairs = paired_results(evidence, evaluated)
    accepted = [item["pair"] for item in pairs if item["accepted"]]
    # Small paired runs can characterize this laboratory host, not prove a
    # universal savings claim. Keep raw differences and excluded pairs.
    return {"schema_version": 1, "source_kind": evidence["evidence_kind"],
            "study_complete": evidence["complete"],
            "preflight_only": evidence.get("preflight_only", False),
            "preflight_blockers": blockers,
            "planned_pairs": evidence["protocol"]["pairs"],
            "accepted_pairs": accepted,
            "comparison_status": ("valid_paired_description" if evidence["complete"] and
                                  len(accepted) == evidence["protocol"]["pairs"] and
                                  len(accepted) >= 3 else "insufficient_complete_pairs"),
            "environment": evidence["environment"], "protocol": evidence["protocol"],
            "arms": evaluated, "pairs": pairs,
            "paired_summary": summarize_pairs(pairs),
            "paired_host_summary": summarize_context_pairs(pairs),
            "interpretation": "Adaptive minus always-on, negative means lower for this metric. "
                              "Each pair is one replicate, not each process sample. "
                              "No cross-host or production inference."}


def markdown_summary(result):
    """Human-readable comparison stays explicit about validity and effect direction."""
    lines = [
        "# KernScope probe experiment report",
        "",
        f"- Complete study: {result['study_complete']}",
        f"- Accepted pairs: {len(result['accepted_pairs'])}/{result['planned_pairs']}",
        f"- Status: `{result['comparison_status']}`",
        "- Direction: adaptive minus always-on (negative = lower).",
        "- CPU: process CPU percent relative to one logical core; not host-total CPU.",
        "- RSS: process resident memory, not kernel BPF map/link memory.",
        "- p95: nearest-rank per-arm window statistic; paired medians use independent arms.",
        "- Probe fraction: time-weighted share of the three standard probes attached.",
        "",
        "## Paired results",
        "",
    ]
    if not result["paired_summary"]:
        lines.append("No independently valid matched pairs. No performance comparison can be made.")
    else:
        lines += ["| Phase | Metric | Median delta | Range | Negative pairs |",
                  "|---|---|---:|---:|---:|"]
        for phase, values in result["paired_summary"].items():
            for metric, stats in values.items():
                lines.append(f"| {phase} | {metric} | {stats['median']:.4f} | "
                             f"{stats['min']:.4f} to {stats['max']:.4f} | "
                             f"{stats['negative_pairs']} |")
    host = result["paired_host_summary"]
    lines += ["", "## Visible host CPU context (supplementary)", ""]
    if host:
        lines.append(f"Host context accepted in {len(host['accepted_pairs'])} matched pairs.")
        lines += ["", "| Phase | Host busy mean delta (pp) | Host iowait mean delta (pp) | Host steal mean delta (pp) |",
                  "|---|---:|---:|---:|"]
        for phase, values in host["phases"].items():
            lines.append(f"| {phase} | {values['host_busy_mean_pct']['median']:.4f} | "
                         f"{values['host_iowait_mean_pct']['median']:.4f} | "
                         f"{values['host_steal_mean_pct']['median']:.4f} |")
        lines.append("These contextual differences include other processes and kernel activity; "
                     "they do not isolate BPF overhead.")
    else:
        lines.append("No matched host CPU context with independently verified coverage. "
                     "Worker-only metrics are not total host CPU cost.")
    if result["preflight_blockers"]:
        lines += ["", "## Preflight blockers", ""]
        lines += ["- " + item.replace("\n", " ").replace("<", "&lt;")
                  for item in result["preflight_blockers"]]
    failed = [item for item in result["pairs"] if not item["accepted"]]
    if failed:
        lines += ["", "## Excluded pairs", ""]
        for item in failed:
            for reason in item["reasons"]:
                # Avoid interpreting log/error text as Markdown table/HTML.
                clean = reason.replace("\n", " ").replace("\r", " ").replace("<", "&lt;")
                lines.append(f"- Pair {item['pair']}: {clean}")
    lines += ["", "## Limits", "",
              "This report is descriptive for the recorded host, binaries, conditions and "
              "independent pairs only. It does not establish a universal CPU or RSS reduction.",
              "A quiet adaptive arm is not valid unless real attachments and successful "
              "snapshot/RPC records are also observed under load, plus successful recovery.", ""]
    return "\n".join(lines)


def atomic_publish(path, contents, source):
    path = Path(path)
    source = Path(source)
    require(path.resolve() != source.resolve() and
            (not path.exists() or not path.samefile(source)),
            "refusing to overwrite raw evidence")
    require(path.parent.is_dir(), "output parent directory does not exist")
    temporary = None
    try:
        with tempfile.NamedTemporaryFile(mode="w", encoding="utf-8", dir=path.parent,
                                         prefix=f".{path.name}.", delete=False) as target:
            temporary = Path(target.name)
            target.write(contents)
            target.flush()
            os.fsync(target.fileno())
        temporary.replace(path)
    finally:
        if temporary is not None and temporary.exists():
            temporary.unlink()


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("evidence", type=Path, help="raw JSON produced by the live runner")
    parser.add_argument("--output", type=Path, help="write verified JSON atomically (default stdout)")
    parser.add_argument("--markdown", type=Path, help="write a readable summary")
    args = parser.parse_args(argv)
    try:
        require(not (args.output and args.markdown and
                     args.output.resolve() == args.markdown.resolve()),
                "JSON and Markdown destinations must be different")
        result = verify_and_summarize(load_evidence(args.evidence))
        payload = json.dumps(result, indent=2, ensure_ascii=False, allow_nan=False)+"\n"
        if args.output:
            atomic_publish(args.output, payload, args.evidence)
        else:
            print(payload, end="")
        if args.markdown:
            atomic_publish(args.markdown, markdown_summary(result), args.evidence)
    except (EvidenceError, OSError) as error:
        print(f"probe evidence error: {error}", file=sys.stderr)
        return 1
    return 0 if result["comparison_status"] == "valid_paired_description" else 2


if __name__ == "__main__":
    raise SystemExit(main())
