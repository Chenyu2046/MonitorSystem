# Same-host adaptive probe overhead experiment

This lab measures **Worker process** CPU time and RSS, comparing adaptive and always-on **standard diagnostic probes** (TCP, block I/O, scheduler). It is separate from the Dec 12/13 historical `bench/probe-incremental` twelve-arm revision experiment (commits `d945925`, `611b505`): that compared two Worker revisions and also had an always-on control. Do not combine those samples with this protocol or treat previous measurements as new results. This runner uses one hash-identified Worker binary, one hash-identified Manager binary, and the same three BPF objects in every arm. Stack profiling is disabled in both modes; the aim is to compare the standard diagnostic-probe policy, not the full profiling pipeline.

## Prerequisites and run

Use a dedicated, authorized Linux VM with a compatible kernel, the project's real CPU and SoftIRQ character devices already installed/readable, and an execution identity already authorized to attach the BPF programs. The runner does not install modules, run `sudo`, change interface settings directly, contact external systems, or enable privileges. Do **not** run it on a shared/production host: the real Worker itself attaches its normal network-monitoring TC programs and the CPU load can affect other processes. Prepare the VM and any required privileges separately according to its administrator's policy.

Build actual Worker + Manager using the project's normal build procedure. In this experiment the Manager must be compiled with `ENABLE_MYSQL=OFF` so every arm has fresh in-memory Manager state and no DB is mutated. Example (provided project dependencies are installed):

```sh
cmake -S . -B build-probe-ab -DCMAKE_BUILD_TYPE=Release \
  -DENABLE_EBPF=ON -DBUILD_MANAGER=ON -DENABLE_MYSQL=OFF \
  -DBUILD_BENCHMARK=OFF
cmake --build build-probe-ab --target worker manager --parallel 2
make -C worker/src/ebpf .output/tcp_diag.bpf.o .output/block_io_diag.bpf.o .output/sched_diag.bpf.o
```

Check prerequisites and immutable artifact hashes first. The output directory must be **new** and its parent must exist. The same CLI, without `--preflight` and with a different new `--out`, is the actual experimental entry point.

```sh
python3 benchmark/probe_reliability/run_probe_ab.py \
  --lab --manager-memory-only \
  --worker build-probe-ab/worker/worker --manager build-probe-ab/manager/manager \
  --bpf-dir worker/src/ebpf/.output \
  --source-revision "$(git rev-parse HEAD)" \
  --out /tmp/kernscope-probe-preflight --preflight
```

Only pass `--source-revision` when that revision really produced the binaries; this is a declared source label, while the binary and BPF hashes are measured independently. A passing preflight is **not** evidence of a successful attachment: only runtime logs can confirm it. The preflight reads executable ELF dependency/symbol metadata and rejects detected MySQL/MariaDB linkage, but cannot prove arbitrary stripped static binaries lack a DB implementation; supplying a real memory-only build remains a prerequisite.

```sh
python3 benchmark/probe_reliability/run_probe_ab.py \
  --lab --manager-memory-only \
  --worker build-probe-ab/worker/worker --manager build-probe-ab/manager/manager \
  --bpf-dir worker/src/ebpf/.output \
  --source-revision "$(git rev-parse HEAD)" \
  --pairs 3 --seed 20261226 --cpu-workers 1 \
  --warmup 10 --idle 20 --load 30 --recovery 45 \
  --out /tmp/kernscope-probe-study
```

`result.json` is atomically updated after each completed arm. Exit code 0 means the preflight passed or all attempted live arms met runner-side validity checks; 2 means invalid setup/preflight, 3 means at least one live arm failed comparability/validity, and 130 means interrupted. Even a 0 does not prove adaptive mode is cheaper: use the independent `report.py` validator to compare complete, valid pairs from raw evidence. A partial or invalid run remains useful for debugging, not a performance claim.

## What is controlled and measured

- Seeded first mode, then counterbalanced pair order; both modes are adjacent within a pair. Fresh Worker/Manager each arm on loopback, same executable hashes and BPF object hashes rechecked before/after every arm. Fresh memory-only Manager, fixed Worker intervals (1 second in all states), fixed cooldown (10 seconds), identical explicit logging and stack-profiling-disabled settings. Logging overhead is included in both arms.
- Warm-up includes readiness confirmation (actual Worker observation plus successful corresponding Manager RPC). Idle, load, and recovery boundaries use monotonic time, with short setup/teardown gaps excluded rather than misclassified as idle. The bound is 2–6 pairs with individual phase and total-duration limits. Idle/load/recovery measurements cover at least 70% of each configured phase and each requires live observations and corresponding successful same-phase RPCs for at least 70% of the registered one-second sample opportunities. Paired comparisons also reject more than 20% difference in actual observation or acknowledgement counts.
- CPU load is 1–4 owned Python processes, each pinned to a different allowed CPU and independently stoppable at its finite monotonic deadline. Their actual CPU exposure is also sampled with each child’s CPU tick delta, elapsed window and pinned CPU in raw evidence; median aggregate load must be at least 50% of one logical CPU per worker. Paired report should exclude pairs whose exposure differs by over 20 percentage points per configured worker; all attempts remain visible. The load must actually stimulate the adaptive state machine; a host that cannot supply a quiet idle baseline or recover to NORMAL will produce an invalid arm, not fabricated evidence.
- Worker CPU uses `(utime+stime delta / CLK_TCK) / actual monotonic wall seconds × 100`, where 100% equals **one logical CPU** (multi-threaded use can exceed 100%). RSS is `/proc/<pid>/stat` resident pages × page size in MiB at window end. Neither measures all kernel-side probe cost, total host CPU, PSS, or production throughput. The runner checks PID start time across samples and refuses reset/reused counters. Window boundaries, CPU tick deltas and RSS page counts are included in raw JSON for independent review.
- `always-on` must truly attach TCP/block-I/O/scheduler once each and maintain them during measured windows. `adaptive` must have a NORMAL idle baseline with no requested probes, activate at least TCP/block-I/O under load, and return to NORMAL with detached probes in final recovery observations. Every measured observation must show requested=attached=successfully read snapshot, no stack probes, no attach failure, and corresponding actual lifecycle events; terminal Manager RPC failures invalidate the measured phase. A numeric zero with no attached probe is **not** a savings measurement.
- No production or cross-machine claims. Report per-arm means/p95 and paired deltas, not pooled observation windows as independent runs. Real BPF kernel CPU work can occur in other processes or interrupt context; this experiment observes Worker user/system CPU and RSS only. The benchmark does not claim lower total-host overhead, live storage latency, or universal savings.

## Evidence and tests

`schema_version=1`, `evidence_kind=live_worker_probe_ab`, `measurement_source=procfs` denote the live runner format. `protocol` records order, durations, cadence and load. `environment` records kernel/architecture, CPU count/affinity, accounting units and executable/object hashes. Each arm records validity and explicit limitations, per-phase boundary times, process windows, typed Worker observations, lifecycle events and RPC outcomes, plus child exit codes. Only known structured log fields are retained, not arbitrary stdout, hostname, addresses, credentials or host paths. Raw evidence stays in a private 0700 directory with 0600 JSON; promote an inspected result, not everything on the machine.

The Python tests here are mechanics and synthetic negative controls for parser, stop/cleanup, sampling, timing/coverage and unavailable probes. They exercise process accounting against a real owned local subprocess, but **do not measure real eBPF probes** and must never be used as experiment data.

```sh
PYTHONDONTWRITEBYTECODE=1 python3 -m unittest discover \
  -s benchmark/probe_reliability -p 'test_*.py' -v
```

## Independent verification

The runner's `valid` flag is necessary, not sufficient. Recompute the raw
process ticks/RSS pages, registered load CPU exposure, phase windows, sample-RPC
joins, and lifecycle timeline with the separate verifier:

```sh
python3 benchmark/probe_reliability/report.py /tmp/kernscope-probe-study/result.json \
  --output /tmp/kernscope-probe-study/verified.json \
  --markdown /tmp/kernscope-probe-study/summary.md
```

Exit `0` means a complete study with at least three independently accepted
paired repetitions; conclusions are still descriptive. Exit `2` means a
syntactically valid but insufficient/blocked study (including preflight-only).
Exit `1` means malformed evidence or an output error. Invalid arms remain in
the report with reasons; raw evidence is never overwritten. The report shows
per-phase adaptive-minus-always-on deltas, paired median and range, effective
probe attachment fraction, and the observed load CPU exposure. It independently
reconciles process counter units and checks that the measured CPU children match
the preregistered CPU assignment. The Markdown and JSON report never transform
a preflight failure or missing diagnostic capability into a savings estimate.

## Export for paper and peer verification

Optional [host CPU context](HOST_CONTEXT.md) is derived independently from
visible `/proc/stat` counters and cgroup quota information. It supplements
Worker process CPU/RSS without attributing other process or whole-host CPU
activity to the BPF probes themselves.

Export only verified matched numeric rows, retaining the complete attempted-arm
status table separately. The CSV uses explicit units, preserves raw negative
deltas, and emits header-only numeric tables for an invalid or preflight-only
study:

```sh
python3 benchmark/probe_reliability/export_tables.py /tmp/kernscope-probe-study/result.json \
  --out /tmp/kernscope-probe-tables
```

For an auditable and portable delivery, freeze the raw bytes, regenerate JSON,
Markdown and CSVs, and compute the unsigned SHA-256 manifest. Use a new output
directory every time:

```sh
python3 benchmark/probe_reliability/evidence_bundle.py create \
  /tmp/kernscope-probe-study/result.json --out /tmp/kernscope-probe-bundle
python3 benchmark/probe_reliability/evidence_bundle.py check /tmp/kernscope-probe-bundle
```

Checking the bundle verifies file hashes and independently reproduces every
derived report/table from raw evidence using the recorded verifier source.
The integrity manifest does not authenticate the source or certify that a
kernel attachment happened. Exit `2` still means the experiment has
insufficient valid pairs, even when a blocked preflight bundle's file hashes
and reproduction checks are all intact. Do not fill the missing numeric cells
in a thesis or résumé from assumptions.
