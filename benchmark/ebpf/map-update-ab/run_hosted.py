#!/usr/bin/env python3
"""KernScope ingress map A/B on dedicated veth endpoints inside one test VM."""
import argparse
import csv
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import re
import statistics
import subprocess
import tempfile
import time

LEFT, RIGHT = "kernmap-tx", "kernmap-rx"
IFACE, PEER = "kmrx0", "kmtx0"
IP, PORT = "10.77.18.2", "5207"
FIELDS = ("bpf_bytes", "bpf_packets", "proc_bytes", "proc_packets", "run_time_ns", "run_cnt")

READER = r"""
#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <inttypes.h>
#include <linux/bpf.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
struct counter { uint64_t rx_bytes, rx_packets, tx_bytes, tx_packets; };
int main(int argc, char **argv) {
    if (argc != 3) return 2;
    uint32_t map_id = strtoul(argv[1], 0, 10), key = strtoul(argv[2], 0, 10);
    int fd = bpf_map_get_fd_by_id(map_id);
    if (fd < 0) { perror("map fd"); return 1; }
    struct bpf_map_info info = {0};
    uint32_t len = sizeof(info);
    if (bpf_obj_get_info_by_fd(fd, &info, &len) ||
        info.key_size != sizeof(key) || info.value_size != sizeof(struct counter) ||
        (info.type != BPF_MAP_TYPE_HASH && info.type != BPF_MAP_TYPE_PERCPU_HASH)) return 1;
    int n = info.type == BPF_MAP_TYPE_PERCPU_HASH ? libbpf_num_possible_cpus() : 1;
    if (n < 1) return 1;
    struct counter *values = calloc(n, sizeof(*values));
    if (!values) return 1;
    if (bpf_map_lookup_elem(fd, &key, values)) { perror("lookup"); return 1; }
    uint64_t bytes = 0, packets = 0;
    for (int i = 0; i < n; ++i) { bytes += values[i].rx_bytes; packets += values[i].rx_packets; }
    printf("{\"map_type\":%u,\"slot_count\":%d,\"bpf_bytes\":%" PRIu64 ",\"bpf_packets\":%" PRIu64 "}\n",
           info.type, n, bytes, packets);
    free(values);
    close(fd);
    return 0;
}
"""


def command(*args, check=True, timeout=30):
    return subprocess.run(args, check=check, timeout=timeout, text=True, stdout=subprocess.PIPE)


def ns(which, *args, check=True, timeout=30):
    return command("ip", "netns", "exec", which, *args, check=check, timeout=timeout)


def dump(path, value):
    path.write_text(json.dumps(value, indent=2) + "\n", encoding="utf-8")


def utc():
    return datetime.now(timezone.utc).isoformat()


def wait_for(predicate, seconds=8):
    until = time.monotonic() + seconds
    while time.monotonic() < until:
        if result := predicate():
            return result
        time.sleep(.2)
    raise RuntimeError("waiting for lab process to become ready timed out")


def stop(process):
    if process.poll() is None:
        process.terminate()
        try:
            process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()


def tcp_stats():
    text = ns(RIGHT, "cat", "/proc/net/dev").stdout
    row = next(parts for line in text.splitlines()
               if (parts := line.strip().split(":", 1))[0] == IFACE)
    fields = row[1].split()
    return {"proc_bytes": int(fields[0]), "proc_packets": int(fields[1])}


def snapshot(program, idx, reader):
    raw = json.loads(command("bpftool", "-j", "prog", "show", "id", str(program)).stdout)
    if isinstance(raw, list):
        if len(raw) != 1:
            raise RuntimeError("unexpected bpftool object count")
        raw = raw[0]
    ids = raw["map_ids"]
    if len(ids) != 1:
        raise RuntimeError("expected one benchmark map per program")
    stats = json.loads(command(str(reader), str(ids[0]), str(idx)).stdout)
    return {**stats, **tcp_stats(), "utc": utc(), "run_time_ns": raw["run_time_ns"],
            "run_cnt": raw["run_cnt"], "prog_id": program}


def flow(run, name, streams, seconds):
    with tempfile.TemporaryFile(mode="w+", encoding="utf-8") as log:
        server = subprocess.Popen(["ip", "netns", "exec", RIGHT, "iperf3", "-s", "-1",
                                   "-B", IP, "-p", PORT, "-J"],
                                  stdout=log, stderr=subprocess.STDOUT)
        try:
            wait_for(lambda: ":" + PORT in ns(RIGHT, "ss", "-ltn").stdout)
            client = ["iperf3", "-c", IP, "-p", PORT, "-u", "-b", "4M", "-l", "512",
                      "-P", str(streams), "-t", str(seconds), "-J"]
            dump(run / (name + "-command.json"), ["ip", "netns", "exec", LEFT, *client])
            result = ns(LEFT, *client, timeout=20)
            client_data = json.loads(result.stdout)
            client_data.pop("system_info", None)  # iperf's uname includes the ephemeral runner hostname.
            dump(run / (name + "-client.json"), client_data)
            if server.wait(timeout=10) != 0:
                raise RuntimeError("iperf3 server failed")
            log.seek(0)
            server_data = json.load(log)
            server_data.pop("system_info", None)
            dump(run / (name + "-server.json"), server_data)
            if "error" in client_data or "error" in server_data:
                raise RuntimeError("iperf3 reported an error")
        finally:
            stop(server)


def single(out, bins, reader, idx, streams, trial, variant):
    run = out / f"streams-{streams}-pair-{trial}-{variant}"
    run.mkdir()
    target = run / "tc-loader.log"
    argv = ["ip", "netns", "exec", RIGHT, str(bins / "map_update_runner"),
            str(bins / (variant + "_update.bpf.o")), str(idx), "40"]
    dump(run / "loader-command.json", argv)
    with target.open("w", encoding="utf-8") as log:
        loader = subprocess.Popen(argv, stdout=log, stderr=subprocess.STDOUT)
        try:
            def ready():
                if loader.poll() is not None:
                    raise RuntimeError(target.read_text())
                return re.search(r"\bREADY prog_id=(\d+)", target.read_text())
            program = int(wait_for(ready)[1])
            flow(run, "warmup", streams, 1)
            pre = snapshot(program, idx, reader)
            dump(run / "start.json", pre)
            flow(run, "window", streams, 4)
            post = snapshot(program, idx, reader)
            dump(run / "end.json", post)
            delta = {k: post[k] - pre[k] for k in FIELDS}
            expected_type = {"global": 1, "percpu": 5}[variant]
            if pre["map_type"] != expected_type or post["map_type"] != expected_type:
                raise RuntimeError("loaded incorrect map type")
            if min(delta.values()) <= 0:
                raise RuntimeError(f"invalid real measurement: {delta}")
            return {"streams": streams, "trial": trial, "variant": variant, **delta,
                    "ns_per_invocation": delta["run_time_ns"] / delta["run_cnt"],
                    "bytes_bias_pct": 100 * (delta["bpf_bytes"] / delta["proc_bytes"] - 1),
                    "packets_bias_pct": 100 * (delta["bpf_packets"] / delta["proc_packets"] - 1)}
        finally:
            stop(loader)
            # The legacy control process can leave the clsact filter behind.
            # This is an exclusively owned, isolated veth, so recreate its qdisc
            # each arm; do not delete filters from any other interface.
            ifp = json.loads(ns(RIGHT, "tc", "-j", "qdisc", "show", "dev", IFACE).stdout)
            if any(q["kind"] == "clsact" for q in ifp):
                ns(RIGHT, "tc", "qdisc", "del", "dev", IFACE, "clsact")


def main():
    cli = argparse.ArgumentParser()
    cli.add_argument("--out", required=True, type=Path)
    cli.add_argument("--bins", required=True, type=Path)
    args = cli.parse_args()
    out, bins = args.out.resolve(), args.bins.resolve()
    out.mkdir(parents=True, exist_ok=False)
    reader_src, reader = bins / "read_map.c", bins / "read_map"
    reader_src.write_text(READER)
    command("cc", "-O2", "-Wall", "-Wextra", str(reader_src), "-lbpf", "-o", str(reader))
    dump(out / "environment.json", {
        "utc": utc(), "commit": command("git", "rev-parse", "HEAD").stdout.strip(),
        "cpu": command("lscpu", "--json").stdout,
        "cpus_visible": len(os.sched_getaffinity(0)),
        "kernel": command("uname", "-srmo").stdout.strip(), "os": Path("/etc/os-release").read_text(),
        "disk": command("lsblk", "-dno", "TYPE,ROTA,SIZE").stdout,
        "memory": Path("/proc/meminfo").read_text().splitlines()[0],
        "iperf": command("iperf3", "--version").stdout.splitlines()[0],
        "topology": "two isolated network namespaces linked by veth on one GitHub-hosted VM; TC ingress only",
        "measurement": "1/4 streams UDP 4 Mbit/s per stream; 512-byte payload; 1s warmup then 4s measured window; seeded key",
        "metric": "BPF program run_time_ns/run_cnt; includes TC BPF lookup/branch/add, excludes user-space aggregation",
        "limitations": "No physical link; virtual CPU scheduling and TC CPU placement uncontrolled; not production PPS."
    })
    stats = Path("/proc/sys/kernel/bpf_stats_enabled")
    original = stats.read_text()
    created = []
    rows = []
    try:
        stats.write_text("1\n")
        for name in (LEFT, RIGHT):
            command("ip", "netns", "add", name)
            created.append(name)
        command("ip", "link", "add", PEER, "netns", LEFT, "type", "veth",
                "peer", "name", IFACE, "netns", RIGHT)
        for name, device, address in ((LEFT, PEER, "10.77.18.1/30"), (RIGHT, IFACE, IP + "/30")):
            ns(name, "ip", "addr", "add", address, "dev", device)
            ns(name, "ip", "link", "set", "dev", device, "up")
            ns(name, "ip", "link", "set", "dev", "lo", "up")
            if ns(name, "ip", "route", "show", "default").stdout.strip():
                raise RuntimeError("lab namespace unexpectedly has a default route")
            for feature in ("tso", "gso", "gro"):
                ns(name, "ethtool", "-K", device, feature, "off", check=False)
            (out / (device + "-features.txt")).write_text(ns(name, "ethtool", "-k", device).stdout)
        idx = json.loads(ns(RIGHT, "ip", "-j", "link", "show", "dev", IFACE).stdout)[0]["ifindex"]
        for streams in (1, 4):
            for trial in (1, 2, 3):
                order = ("global", "percpu") if (trial + (streams == 4)) % 2 else ("percpu", "global")
                for variant in order:
                    row = single(out, bins, reader, idx, streams, trial, variant)
                    rows.append(row)
                    with (out / "windows.csv").open("w", newline="") as csvfile:
                        writer = csv.DictWriter(csvfile, fieldnames=list(row))
                        writer.writeheader()
                        writer.writerows(rows)
                    print(json.dumps(row), flush=True)
    finally:
        for name in reversed(created):
            command("ip", "netns", "delete", name, check=False)
        stats.write_text(original)
    pairs = []
    for streams in (1, 4):
        results = []
        for i in (1, 2, 3):
            arms = {r["variant"]: r["ns_per_invocation"] for r in rows
                    if r["streams"] == streams and r["trial"] == i}
            results.append(100 * (1 - arms["percpu"] / arms["global"]))
        variants = {}
        for variant in ("global", "percpu"):
            subset = [r for r in rows if r["streams"] == streams and r["variant"] == variant]
            variants[variant] = {
                f"median_{key}": statistics.median(r[key] for r in subset)
                for key in ("ns_per_invocation", "bytes_bias_pct", "packets_bias_pct")
            }
        pairs.append({"streams": streams, "matched_cost_reductions_pct": results,
                      "median_matched_cost_reduction_pct": statistics.median(results), **variants})
    dump(out / "summary.json", pairs)
    print(json.dumps(pairs, indent=2))


if __name__ == "__main__":
    main()
