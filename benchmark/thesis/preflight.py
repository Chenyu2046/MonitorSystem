#!/usr/bin/env python3
"""Record the experiment host and check prerequisites without changing it."""
import argparse
import datetime
import json
import os
from pathlib import Path
import platform
import shutil
import stat
import subprocess
import sys


def command(*args):
    try:
        p = subprocess.run(args, text=True, capture_output=True, timeout=8)
        return dict(command=args, exit_code=p.returncode, stdout=p.stdout.strip(),
                    stderr=p.stderr.strip())
    except (OSError, subprocess.TimeoutExpired) as e:
        return dict(command=args, exit_code=None, stdout="", stderr=str(e))


def char_device(path):
    try:
        return stat.S_ISCHR(Path(path).stat().st_mode)
    except OSError:
        return False


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--role", choices=["worker", "manager"], required=True)
    p.add_argument("--out", type=Path, required=True)
    p.add_argument("--require-network", action="store_true", help="require iperf3 in PATH")
    args = p.parse_args()
    wanted = (["stress-ng", "fio", "clang", "bpftool", "cmake"] if args.role == "worker"
              else ["docker", "node", "npm"])
    if args.require_network:
        wanted.append("iperf3")
    tools = {x: shutil.which(x) for x in wanted}
    versions = {x: command(path, "version" if x == "docker" else "--version")
                for x, path in tools.items() if path}
    missing = [name for name, path in tools.items() if not path]
    checks = {}
    if args.role == "worker":
        checks["kernel_headers"] = (
            Path("/lib/modules") / platform.release() / "build" / "Makefile").is_file()
        checks["kernel_btf"] = Path("/sys/kernel/btf/vmlinux").is_file()
        checks["cpu_stat_device"] = char_device("/dev/cpu_stat_monitor")
        checks["softirq_device"] = char_device("/dev/cpu_softirq_monitor")
        missing.extend(k for k, ok in checks.items() if not ok)
        if "fio" in versions and not versions["fio"]["stdout"].startswith("fio-"):
            missing.append("fio (Flexible I/O Tester)")
    elif tools["docker"]:
        versions["compose"] = command(tools["docker"], "compose", "version")
        if versions["compose"]["exit_code"] != 0:
            missing.append("docker compose")
    record = {
        "utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
        "role": args.role, "hostname": platform.node(),
        "platform": platform.platform(), "kernel": platform.release(),
        "arch": platform.machine(), "lscpu": command("lscpu"),
        "cpu_logical": os.cpu_count(),
        "meminfo_kiB": {line.split(":")[0]: int(line.split()[1]) for line in
                        Path("/proc/meminfo").read_text().splitlines()
                        if line.startswith(("MemTotal:", "MemAvailable:"))},
        "disk": command("lsblk", "-b", "-J", "-o", "NAME,TYPE,SIZE,ROTA,MODEL,FSTYPE"),
        "os_release": Path("/etc/os-release").read_text(),
        "git": command("git", "rev-parse", "HEAD"),
        "git_dirty": command("git", "status", "--porcelain", "--untracked-files=no"),
        "tools": versions, "checks": checks, "missing": missing,
        "not_checked": ["internal link bandwidth", "gRPC and MySQL writes",
                        "privileged BPF attachment", "experimental workload"],
    }
    args.out.parent.mkdir(parents=True, exist_ok=True)
    with args.out.open("x", encoding="utf-8") as f:
        json.dump(record, f, indent=2, ensure_ascii=False)
        f.write("\n")
    print(str(args.out) + (": missing " + ", ".join(missing) if missing else ": inventory checks passed"))
    return bool(missing)


if __name__ == "__main__":
    sys.exit(main())
