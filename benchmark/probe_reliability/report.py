#!/usr/bin/env python3
"""Independent verifier and paired report for the live Worker probe experiment.

This module deliberately consumes the emitted raw measurements, never the
runner's summary. A validated run is evidence for this host/build, not a
production or cross-host performance guarantee.
"""
import argparse
import json
import math
import re
from pathlib import Path

MODES = ("adaptive", "always-on")
PHASES = ("warmup", "idle", "load", "recovery")
MEASURED_PHASES = PHASES[1:]
PROBES = frozenset({"TCP", "BLOCK_IO", "SCHEDULER"})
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
    integer(get(protocol, "seed", where), "protocol.seed")
    durations = obj(get(protocol, "phase_seconds", where), "protocol.phase_seconds")
    require(set(durations) == set(PHASES), "protocol.phase_seconds: phase set")
    for phase in PHASES:
        number(durations[phase], f"protocol.phase_seconds.{phase}", 1)
    cadence = number(get(protocol, "sample_interval_s", where),
                     "protocol.sample_interval_s", 0.05)
    require(cadence < min(durations.values()), "sampling cadence exceeds phase duration")
    integer(get(protocol, "cpu_workers", where), "protocol.cpu_workers", 1)
    order = arr(get(protocol, "order", where), "protocol.order")
    require(len(order) == pairs, "protocol.order: pair count differs")
    for index, pair in enumerate(order, 1):
        require(pair == list(MODES) or pair == list(reversed(MODES)),
                f"protocol.order[{index}]: expected one arm of each mode")
    return protocol


def digest(value, where):
    require(isinstance(value, str) and re.fullmatch(r"[0-9a-f]{64}", value),
            f"{where}: expected lowercase SHA-256")
    return value


def validate_environment(environment):
    where = "environment"
    obj(environment, where)
    for key in ("kernel", "arch"):
        string(get(environment, key, where), f"{where}.{key}")
    for key in ("logical_cpus", "affinity_cpus", "clock_ticks", "page_size"):
        integer(get(environment, key, where), f"{where}.{key}", 1)
    require(environment["affinity_cpus"] <= environment["logical_cpus"],
            "CPU affinity exceeds logical CPU count")
    for key in ("worker_sha256", "manager_sha256"):
        digest(get(environment, key, where), f"{where}.{key}")
    hashes = obj(get(environment, "bpf_sha256", where), f"{where}.bpf_sha256")
    for name, value in hashes.items():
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
    validate_environment(get(evidence, "environment", where))
    boolean(get(evidence, "complete", where), f"{where}.complete")
    arr(get(evidence, "arms", where), f"{where}.arms")
    require(evidence["protocol"]["cpu_workers"] <= evidence["environment"]["affinity_cpus"],
            "workload workers exceed available affinity CPUs")
    return evidence
