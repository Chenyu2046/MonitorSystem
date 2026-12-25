"""Preregister and fingerprint the same-binary, same-host comparison."""
import argparse
import hashlib
import os
from pathlib import Path
import platform
import random
import re
import secrets
import stat
import subprocess

from host_context import environment_context


BPF_OBJECTS = ("tcp_diag.bpf.o", "block_io_diag.bpf.o", "sched_diag.bpf.o")
DEVICES = ("/dev/cpu_stat_monitor", "/dev/cpu_softirq_monitor")


def bounded(lo, hi):
    def convert(raw):
        try:
            value = int(raw)
        except ValueError as error:
            raise argparse.ArgumentTypeError("require an integer") from error
        if not lo <= value <= hi:
            raise argparse.ArgumentTypeError(f"require [{lo}, {hi}]")
        return value
    return convert


def parse_args(argv=None):
    parser = argparse.ArgumentParser(description="Paired KernScope diagnostic probe overhead on one dedicated Linux lab host")
    parser.add_argument("--lab", required=True, action="store_true", help="confirm this host is authorized and dedicated to the bounded test")
    parser.add_argument("--worker", required=True, type=Path, help="actual ENABLE_EBPF=ON Worker executable")
    parser.add_argument("--manager", required=True, type=Path, help="actual ENABLE_MYSQL=OFF Manager executable")
    parser.add_argument("--manager-memory-only", required=True, action="store_true", help="confirm Manager was built without MySQL support")
    parser.add_argument("--bpf-dir", required=True, type=Path, help="directory containing compiled diagnostic BPF objects")
    parser.add_argument("--out", required=True, type=Path, help="new private evidence directory (never overwritten)")
    parser.add_argument("--preflight", action="store_true", help="only fingerprint and check prerequisites; start no processes")
    parser.add_argument("--pairs", type=bounded(2, 6), default=3)
    parser.add_argument("--seed", type=bounded(0, 2**31 - 1), default=20261226)
    parser.add_argument("--warmup", type=bounded(5, 45), default=10)
    parser.add_argument("--idle", type=bounded(5, 120), default=20)
    parser.add_argument("--load", type=bounded(8, 120), default=30)
    parser.add_argument("--recovery", type=bounded(15, 120), default=45)
    parser.add_argument("--cpu-workers", type=bounded(1, 4), default=1)
    parser.add_argument("--source-revision", help="optional declared source revision; binary hashes are independently recorded")
    opts = parser.parse_args(argv)
    if 2 * opts.pairs * (opts.warmup + opts.idle + opts.load + opts.recovery + 70) > 2400:
        parser.error("combined planned phases and startup/cleanup allowance exceed 40 minutes")
    if opts.source_revision and not re.fullmatch(r"[0-9a-f]{40}", opts.source_revision):
        parser.error("--source-revision must be a full lowercase Git SHA")
    if not hasattr(os, "sched_getaffinity") or platform.system() != "Linux":
        parser.error("require Linux procfs and scheduler affinity")
    if opts.cpu_workers > len(os.sched_getaffinity(0)):
        parser.error("load worker count exceeds available CPU affinity")
    for name in ("worker", "manager", "bpf_dir", "out"):
        setattr(opts, name, getattr(opts, name).resolve())
    return opts


def protocol_for(opts):
    # Alternate first mode after a seeded initial choice, keeping arms adjacent
    # so environmental drift is smaller than an unpaired block by policy.
    first = random.Random(opts.seed).choice(("adaptive", "always-on"))
    second = "always-on" if first == "adaptive" else "adaptive"
    return {"pairs": opts.pairs, "seed": opts.seed, "sample_interval_s": 1,
            "phase_seconds": {name: getattr(opts, name) for name in ("warmup", "idle", "load", "recovery")},
            "cpu_workers": opts.cpu_workers, "load_cpus": sorted(os.sched_getaffinity(0))[:opts.cpu_workers],
            "cooldown_sec": 10, "minimum_load_cpu_percent_per_worker": 50,
            "maximum_paired_load_cpu_difference_per_worker": 20,
            "order": [[first, second] if i % 2 == 0 else [second, first] for i in range(opts.pairs)]}


def sha256_file(path):
    hashed = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(128 * 1024), b""):
            hashed.update(chunk)
    return hashed.hexdigest()


def artifact_hashes(opts):
    result = {"worker_sha256": None, "manager_sha256": None, "bpf_sha256": {}}
    blockers = []
    for name, path in (("worker", opts.worker), ("manager", opts.manager)):
        try:
            if not path.is_file() or not os.access(path, os.X_OK):
                raise OSError("not executable")
            result[name + "_sha256"] = sha256_file(path)
        except OSError:
            blockers.append(name + "_binary_unavailable")
    for name in BPF_OBJECTS:
        try:
            if not (opts.bpf_dir / name).is_file():
                raise OSError("not regular")
            result["bpf_sha256"][name] = sha256_file(opts.bpf_dir / name)
        except OSError:
            blockers.append("missing_bpf_object:" + name)
            result["bpf_sha256"][name] = None
    return result, blockers


def read_optional(path):
    try:
        return Path(path).read_text(encoding="ascii").strip()
    except (OSError, UnicodeError):
        return None


def environment(opts):
    artifacts, blockers = artifact_hashes(opts)
    # Do not capture hostname, interface addresses, full environment, or paths.
    env = {"kernel": platform.release(), "arch": platform.machine(),
           "logical_cpus": os.cpu_count(), "affinity_cpus": len(os.sched_getaffinity(0)),
           "clock_ticks": os.sysconf("SC_CLK_TCK"), "page_size": os.sysconf("SC_PAGE_SIZE"),
           "python": platform.python_version(), "source_revision_declared": opts.source_revision,
           "cgroup_root_cpu_max": read_optional("/sys/fs/cgroup/cpu.max"),
           "cgroup_root_memory_max": read_optional("/sys/fs/cgroup/memory.max"),
           **environment_context(), **artifacts}
    for device in DEVICES:
        try:
            if not stat.S_ISCHR(os.stat(device).st_mode) or not os.access(device, os.R_OK):
                raise OSError("not readable character device")
        except OSError:
            blockers.append("missing_or_unreadable_kernel_device:" + Path(device).name)
    if env["logical_cpus"] is None or env["logical_cpus"] > 256:
        blockers.append("unsupported_configured_cpu_count")
    if env["manager_sha256"] is not None:
        try:
            # A declaration is required too: absent dynamic symbols is not
            # formal proof that arbitrary stripped binaries lack static MySQL.
            inspected = subprocess.run(["readelf", "-dW", "-sW", str(opts.manager)],
                                       capture_output=True, text=True, timeout=8, check=True)
            if re.search(r"(?i)lib(?:mysqlclient|mariadb)|\bmysql_real_connect\b", inspected.stdout):
                blockers.append("manager_links_mysql")
        except (OSError, subprocess.SubprocessError):
            blockers.append("manager_elf_inspection_failed")
    return env, blockers


def base_environment():
    # Strip inherited proxies, deployment credentials, and mutable KernScope
    # settings. The two arms share precisely this runtime environment except
    # for the explicit policy variable.
    out = {key: os.environ[key] for key in ("PATH", "LD_LIBRARY_PATH") if key in os.environ}
    out.update({"LC_ALL": "C", "LANG": "C", "PYTHONUNBUFFERED": "1", "PYTHONDONTWRITEBYTECODE": "1",
                "MONITOR_VERBOSE_METRICS": "0", "MONITOR_PERF_TRACE": "0", "MONITOR_PERF_LOG": "0",
                "MONITOR_HEALTH_TRACE": "0", "HEALTH_MIN_HISTORY_SEC": "30"})
    # If the caller supplied a mistakenly MySQL-enabled binary despite the
    # preflight, deliberately prevent it from using inherited/default DB creds.
    out.update({"MONITOR_MYSQL_HOST": "127.0.0.1", "MONITOR_MYSQL_USER": "kernscope_probe_ab_disabled",
                "MONITOR_MYSQL_PASSWORD": secrets.token_hex(16), "MONITOR_MYSQL_DATABASE": "kernscope_probe_ab_disabled"})
    return out


def worker_environment(opts, base, mode):
    return {**base, "KERNSCOPE_PROBE_MODE": mode, "KERNSCOPE_BENCH_DISABLE_STACK_PROFILING": "1",
            "KERNSCOPE_DIAGNOSTIC_LOG": "1", "KERNSCOPE_NORMAL_INTERVAL_MS": "1000",
            "KERNSCOPE_SUSPECT_INTERVAL_MS": "1000", "KERNSCOPE_DIAGNOSTIC_INTERVAL_MS": "1000",
            "KERNSCOPE_COOLDOWN_SEC": "10", "KERNSCOPE_PROFILING_DURATION_SEC": "15",
            "KERNSCOPE_PROFILE_SAMPLE_HZ": "49", "KERNSCOPE_EBPF_OBJECT_DIR": str(opts.bpf_dir)}
