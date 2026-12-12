#!/usr/bin/env python3
"""Run one bounded KernScope experiment and capture Worker process evidence."""
import argparse
import csv
import ipaddress
import json
import math
import os
from pathlib import Path
import shutil
import signal
import statistics
import subprocess
import tempfile
import time
from datetime import datetime, timezone

PRIVATE_V4 = tuple(ipaddress.ip_network(net) for net in (
    "10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16"
))
PROC = Path("/proc")


def utc_now():
    return datetime.now(timezone.utc).isoformat(timespec="milliseconds")


def bounded(lo, hi):
    def convert(value):
        number = int(value)
        if not lo <= number <= hi:
            raise argparse.ArgumentTypeError(f"must be in [{lo}, {hi}]")
        return number
    return convert


def private_ipv4(value):
    try:
        address = ipaddress.IPv4Address(value)
    except ValueError as exc:
        raise argparse.ArgumentTypeError("use a private IPv4 address, not a hostname") from exc
    if not any(address in net for net in PRIVATE_V4):
        raise argparse.ArgumentTypeError("only RFC1918 lab peers are supported")
    return str(address)


def process_snapshot(pid):
    # The parenthesized comm field can itself contain spaces and right parens.
    raw = (PROC / str(pid) / "stat").read_text()
    fields = raw.rsplit(")", 1)[1].split()
    if fields[0] in {"Z", "X"}:
        raise RuntimeError("Worker is no longer running")
    return int(fields[19]), int(fields[11]) + int(fields[12]), int(fields[21])


def available_mib():
    text = (PROC / "meminfo").read_text()
    free = next(int(line.split()[1]) // 1024 for line in text.splitlines()
                if line.startswith("MemAvailable:"))
    # Honor the effective cgroup v2 budget where readable, including ancestors.
    cgroup = next((x[3:] for x in (PROC / "self/cgroup").read_text().splitlines()
                   if x.startswith("0::")), "/")
    parent = Path("/sys/fs/cgroup")
    folder = parent / cgroup.lstrip("/")
    for path in (folder, *folder.parents):
        if path != parent and parent not in path.parents:
            continue
        try:
            raw = (path / "memory.max").read_text().strip()
            if raw != "max":
                used = int((path / "memory.current").read_text().strip())
                free = min(free, max(0, (int(raw) - used) // (1024 * 1024)))
        except OSError:
            pass
    return free


def parse_args(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--lab", action="store_true", required=True,
                        help="confirm the host and optional peer are dedicated, authorized lab machines")
    parser.add_argument("--scenario", required=True,
                        choices=("normal", "cpu", "memory", "disk", "network"))
    parser.add_argument("--worker-pid", type=bounded(2, 2**31 - 1), required=True)
    parser.add_argument("--mode", required=True, choices=("always-on", "adaptive"),
                        help="label only; configure and validate the Worker's policy separately")
    parser.add_argument("--out", type=Path, required=True,
                        help="new evidence directory outside this repository")
    for name, default in (("baseline", 30), ("fault", 60), ("recovery", 60)):
        parser.add_argument("--" + name, type=bounded(1, 900), default=default, metavar="SECONDS")
    parser.add_argument("--interval", type=bounded(1, 10), default=1, metavar="SECONDS")
    parser.add_argument("--cpu-workers", type=bounded(1, 16), default=2)
    parser.add_argument("--memory-mib", type=bounded(64, 2048), default=512)
    parser.add_argument("--fio-dir", type=Path, help="existing directory on a dedicated lab scratch disk")
    parser.add_argument("--fio-mib", type=bounded(16, 512), default=128)
    parser.add_argument("--iperf-peer", type=private_ipv4)
    parser.add_argument("--iperf-port", type=bounded(1024, 65535), default=5201)
    parser.add_argument("--iperf-mbps", type=bounded(1, 500), default=50)
    opts = parser.parse_args(argv)
    if opts.scenario == "disk" and not opts.fio_dir:
        parser.error("--scenario disk requires --fio-dir")
    if opts.scenario == "network" and not opts.iperf_peer:
        parser.error("--scenario network requires --iperf-peer")
    return opts


def fault_command(opts, fio_file=None):
    n = str(opts.fault)
    s = opts.scenario
    if s == "normal":
        return []
    if s == "cpu":
        ncpu = len(os.sched_getaffinity(0))
        if opts.cpu_workers > ncpu:
            raise ValueError(f"--cpu-workers exceeds the {ncpu} visible CPUs")
        return ["stress-ng", "--cpu", str(opts.cpu_workers), "--timeout", n+"s", "--metrics-brief"]
    if s == "memory":
        budget = max(0, available_mib() - 256) // 2
        if opts.memory_mib > budget:
            raise ValueError(f"--memory-mib exceeds current conservative budget ({budget} MiB)")
        return ["stress-ng", "--vm", "1", "--vm-bytes", f"{opts.memory_mib}M",
                "--vm-keep", "--timeout", n+"s", "--metrics-brief"]
    if s == "disk":
        if fio_file is None or not fio_file.is_file():
            raise ValueError("fio requires the run's own regular scratch file")
        return ["fio", "--name=kernscope-thesis", f"--filename={fio_file.name}",
                "--rw=randrw", "--bs=4k", "--direct=1", "--iodepth=1",
                f"--size={opts.fio_mib}M", "--time_based", f"--runtime={n}",
                "--output-format=json"]
    return ["iperf3", "-c", opts.iperf_peer, "-p", str(opts.iperf_port), "-t", n,
            "-b", f"{opts.iperf_mbps}M", "-J"]


def stop_child(proc):
    if proc is None or proc.poll() is not None:
        return
    for sig in (signal.SIGTERM, signal.SIGKILL):
        try:
            os.killpg(proc.pid, sig)
        except ProcessLookupError:
            return
        try:
            proc.wait(timeout=3)
            return
        except subprocess.TimeoutExpired:
            pass


def nearest_p95(values):
    ordered = sorted(values)
    return ordered[math.ceil(0.95 * len(ordered)) - 1]


def summarize(rows):
    report = {}
    for phase in ("baseline", "fault", "control", "recovery"):
        selection = [r for r in rows if r["phase"] == phase]
        if not selection:
            continue
        report[phase] = {"sample_count": len(selection)}
        for key in ("cpu_percent_one_core", "rss_mib"):
            series = [r[key] for r in selection]
            report[phase][key] = {"mean": statistics.mean(series),
                                  "p95": nearest_p95(series)}
    return report


def run(opts):
    repo = Path(__file__).resolve().parents[2]
    out = opts.out.resolve()
    if repo == out or repo in out.parents:
        raise ValueError("evidence output must be outside the repository")
    worker_start, _, _ = process_snapshot(opts.worker_pid)
    if opts.scenario == "disk":
        scratch = opts.fio_dir.resolve(strict=True)
        if repo == scratch or repo in scratch.parents:
            raise ValueError("fio scratch must be outside the checkout")
        if shutil.disk_usage(scratch).free < (opts.fio_mib + 256) * 1024**2:
            raise ValueError("insufficient scratch space plus 256 MiB reserve")
    else:
        scratch = None

    supported_tools = {"cpu": "stress-ng", "memory": "stress-ng",
                       "disk": "fio", "network": "iperf3"}
    tool = supported_tools.get(opts.scenario)
    if tool and not shutil.which(tool):
        raise ValueError(f"required program missing: {tool}")

    out.mkdir(parents=True, exist_ok=False, mode=0o700)
    meta = vars(opts).copy()
    meta.update(started_utc=utc_now(), cpu_percent_definition="100% is one logical CPU",
                phase_events=[], fault_exit_code=None, complete=False)
    samples = []
    fault_process = None
    fio_context = None
    tick_rate = os.sysconf("SC_CLK_TCK")
    page_mib = os.sysconf("SC_PAGE_SIZE") / 1024**2
    began = time.monotonic()

    def event(label, action):
        meta["phase_events"].append({"phase": label, "event": action,
                                    "utc": utc_now(), "elapsed_s": time.monotonic()-began})

    def sample_phase(label, seconds, csv_handle, csv_stream, process=None):
        event(label, "start")
        try:
            previous = time.monotonic()
            phase_deadline = previous + seconds
            start_id, previous_ticks, _ = process_snapshot(opts.worker_pid)
            if start_id != worker_start:
                raise RuntimeError("Worker PID no longer identifies the original process")
            while True:
                remaining = phase_deadline - time.monotonic()
                if remaining <= 1e-4:
                    return
                time.sleep(min(opts.interval, remaining))
                now = time.monotonic()
                start_id, ticks, rss_pages = process_snapshot(opts.worker_pid)
                if start_id != worker_start:
                    raise RuntimeError("Worker PID changed during the run")
                process_alive = None if process is None else process.poll() is None
                if process_alive is False and now < phase_deadline - 1.0:
                    meta.setdefault("early_fault_exit_observed", {
                        "utc": utc_now(), "remaining_s": phase_deadline-now})
                row = {"timestamp_utc": utc_now(), "elapsed_s": round(now-began, 6),
                       "phase": label, "window_s": round(now-previous, 6),
                       "cpu_percent_one_core": round((ticks-previous_ticks)/tick_rate/(now-previous)*100, 6),
                       "rss_mib": round(rss_pages*page_mib, 6),
                       "fault_process_alive": ("" if process_alive is None else int(process_alive))}
                csv_handle.writerow(row)
                csv_stream.flush()
                samples.append(row)
                previous, previous_ticks = now, ticks
        finally:
            event(label, "end")

    fields = ("timestamp_utc", "elapsed_s", "phase", "window_s",
              "cpu_percent_one_core", "rss_mib", "fault_process_alive")
    try:
        if scratch is not None:
            fio_context = tempfile.TemporaryDirectory(dir=scratch, prefix="kernscope-thesis-")
            fio_file = Path(fio_context.name) / "fio-test.bin"
            fio_file.touch(mode=0o600, exist_ok=False)
        else:
            fio_file = None
        argv = fault_command(opts, fio_file)
        meta.update(fault_argv=argv, fault_workdir=fio_context.name if fio_context else None)
        with (out/"worker.csv").open("w", newline="") as csv_stream, \
                (out/"fault.stdout").open("wb") as stdout, \
                (out/"fault.stderr").open("wb") as stderr:
            writer = csv.DictWriter(csv_stream, fields)
            writer.writeheader()
            sample_phase("baseline", opts.baseline, writer, csv_stream)
            if argv:
                event("fault", "launch")
                fault_process = subprocess.Popen(
                    argv, stdout=stdout, stderr=stderr, start_new_session=True,
                    cwd=fio_context.name if fio_context else None)
            sample_phase("fault" if argv else "control", opts.fault, writer, csv_stream, fault_process)
            if fault_process is not None:
                try:
                    meta["fault_exit_code"] = fault_process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    meta["fault_timed_out"] = True
                    stop_child(fault_process)
                    meta["fault_exit_code"] = fault_process.returncode
                event("fault", "process_exit_observed")
            sample_phase("recovery", opts.recovery, writer, csv_stream)
        if fault_process is not None and meta["fault_exit_code"] != 0:
            raise RuntimeError("fault command did not complete successfully; inspect fault.stderr")
        if "early_fault_exit_observed" in meta:
            raise RuntimeError("fault command stopped significantly before the requested duration")
        meta["complete"] = True
    except (Exception, KeyboardInterrupt) as exc:
        meta["error"] = f"{type(exc).__name__}: {exc}"
        raise
    finally:
        stop_child(fault_process)
        if fio_context is not None:
            fio_context.cleanup()
        meta["finished_utc"] = utc_now()
        (out/"metadata.json").write_text(json.dumps(meta, indent=2, default=str)+"\n")
        (out/"summary.json").write_text(json.dumps(summarize(samples), indent=2)+"\n")
    print(f"Completed {opts.scenario}/{opts.mode}; evidence: {out}")


def main():
    def interrupted(_signal, _frame):
        raise KeyboardInterrupt("SIGTERM")
    signal.signal(signal.SIGTERM, interrupted)
    try:
        run(parse_args())
    except (KeyboardInterrupt, OSError, RuntimeError, ValueError) as exc:
        raise SystemExit(f"Run not complete: {exc}") from exc


if __name__ == "__main__":
    main()
