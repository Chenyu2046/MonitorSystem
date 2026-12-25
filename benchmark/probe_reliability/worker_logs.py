"""Parse only typed experiment evidence; never persist raw host identifiers or logs."""
import time


MODES = {"adaptive", "always-on"}
STANDARD_PROBES = ("TCP", "BLOCK_IO", "SCHEDULER")
ALL_PROBES = STANDARD_PROBES + ("ONCPU", "OFFCPU")
STATES = {"NORMAL", "SUSPECT", "DIAGNOSTIC", "PROFILING", "COOLDOWN"}
EVENTS = {"attached", "detached", "attach_failed", "attach_unavailable"}


def fields(text):
    result = {}
    for token in text.split():
        if "=" not in token:
            raise ValueError("unexpected diagnostic log token")
        key, value = token.split("=", 1)
        if not key or key in result:
            raise ValueError("duplicate or missing diagnostic log key")
        result[key] = value
    return result


def flag(mapping, name):
    if mapping[name] not in ("0", "1"):
        raise ValueError(f"invalid bit {name}")
    return mapping[name] == "1"


def integer(mapping, name, minimum=None):
    value = int(mapping[name])
    if minimum is not None and value < minimum:
        raise ValueError(f"invalid integer {name}")
    return value


def choice(mapping, name, choices):
    if mapping[name] not in choices:
        raise ValueError(f"invalid value for {name}")
    return mapping[name]


def parse_startup(kv):
    result = {"probe_mode": choice(kv, "probe_mode", MODES)}
    for name in ("stack_profiling_enabled", "ebpf_compiled"):
        result[name] = flag(kv, name)
    for name in ("normal_interval_ms", "suspect_interval_ms", "diagnostic_interval_ms",
                 "profiling_duration_sec", "profiling_sample_hz", "cooldown_sec"):
        result[name] = integer(kv, name, 1)
    return result


def parse_observation(kv):
    row = {
        "state": choice(kv, "state", STATES),
        "state_before": choice(kv, "state_before", STATES),
        "sample_sequence": integer(kv, "sample_sequence", 1),
        "ready": flag(kv, "probes_ready"),
        "snapshot_ok": flag(kv, "snapshot_ok"),
        "requested": [], "attached": [], "failed": [], "probe_snapshot_ok": [],
        "probe_status": {},
    }
    for probe in ALL_PROBES:
        status = {}
        for name in ("requested", "attached", "available", "snapshot_ok"):
            status[name] = flag(kv, f"{probe}_{name}")
        for name in ("attach_error", "snapshot_error", "retry_count"):
            status[name] = integer(kv, f"{probe}_{name}", 0 if name == "retry_count" else None)
        row["probe_status"][probe] = status
        if status["requested"]:
            row["requested"].append(probe)
            if not status["attached"]:
                row["failed"].append(probe)
        if status["attached"]:
            row["attached"].append(probe)
        if status["snapshot_ok"] and status["attached"]:
            row["probe_snapshot_ok"].append(probe)
    if set(row["attached"]) - set(row["requested"]):
        raise ValueError("attached probe was not requested")
    for probe in row["attached"]:
        if not row["probe_status"][probe]["available"]:
            raise ValueError("attached probe marked unavailable")
    expected = ",".join(f"{p}:{'attached' if p in row['attached'] else 'failed'}" for p in row["requested"])
    if kv.get("active_probes") != expected:
        raise ValueError("summary conflicts with detailed probe flags")
    return row


def parse_line(line, receipt_ns=None):
    """Return (record type, monotonic timestamp, sanitized record) or None.

    Every snapshot, lifecycle and RPC line must carry the producer's
    steady-clock nanoseconds on Linux to avoid delayed-pipe bias. Older
    revisions without that contract are deliberately rejected.
    """
    receipt = time.monotonic_ns() if receipt_ns is None else receipt_ns
    prefix, sep, tail = line.rstrip("\r\n").partition(" ")
    if not sep or prefix not in {"[KernScopeExperiment]", "[KernScope]", "[KernScopeProbe]", "[KernScopeRpc]"}:
        return None
    kv = fields(tail)
    if prefix == "[KernScopeExperiment]":
        return "startup", receipt, parse_startup(kv)
    if prefix == "[KernScope]":
        return "observation", integer(kv, "monotonic_ns", 1), parse_observation(kv)
    if prefix == "[KernScopeRpc]":
        return "rpc", integer(kv, "monotonic_ns", 1), {
            "sample_sequence": integer(kv, "sample_sequence", 1), "success": flag(kv, "success")}
    return "lifecycle", integer(kv, "monotonic_ns", 1), {
        "probe": choice(kv, "probe", ALL_PROBES), "event": choice(kv, "event", EVENTS),
        "mode": choice(kv, "mode", MODES), "error": integer(kv, "error")}
