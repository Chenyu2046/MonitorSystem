# KernScope Probe reliability acceptance (2026-12-26, UTC+8)

Final pre-evidence repository revision: `edbf73c88ebe048496404d18f96bf557d74ddac6`, tree `77b9483bcacae740141916f04754fd9f342e9792`.
The actual final native Worker/Manager binaries were built and tested at local
revision `6f9696f0eea0cb356fbdfe4feb625b43aba2b4b9`, whose byte-identical
source tree `3eb2e0feea3e793b02f0404560a3c5b9bcd30df1` was independently
retrieved from remote branch commit
`89c5f4c26e70d27daad3b74688297f1a980453b6`. Only deterministic CSV
serialization and Git checkout attributes were added afterwards; the original
native binaries and all CTest cases were rerun. GitHub's authenticated
connector reconstructs commits, so local/remote commit SHA may differ while
the code tree stays identical.

## Actual local acceptance

| Gate | Result | Scope |
|---|---|---|
| Original baseline main, Debug, eBPF/MySQL OFF | 12/12 CTest PASS | main `b5c7368f` |
| Final Debug, eBPF/MySQL OFF | 22/22 CTest PASS | Real Worker/Manager and assertion-enabled tests |
| Final Release, eBPF ON, MySQL OFF | 22/22 CTest PASS | Real Worker/Manager, generated BPF skeleton and libbpf-linked tests |
| Python experiment, report, host context and evidence tests | 106 tests PASS | Real process and procfs accounting mechanics plus negative controls; not live eBPF measurements |
| Six BPF C sources | 6/6 compiled to actual 64-bit eBPF ELF | Clang 19, strict warnings; no kernel attachment |
| Privileged live regression | Executable built | Not executed locally |
| Integrated focused ASan+UBSan | 12/12 CTest PASS | eBPF OFF; LeakSanitizer disabled due sandbox limitations |
| Actual final preflight and independent evidence bundle | Exit 2 on all three commands, integrity OK | Actual Worker/Manager and three standard object hashes; 0/3 valid pairs and zero experiment arms |
| Remote history before final evidence/export hardening | 109 independently verified nonempty commits | Retrieved exact branch and byte-compared the complete source tree; no squash or force-push |

Actual logs, with only local workspace prefixes removed:
[Debug](local-debug-ctest-20261226.txt),
[Release/eBPF](local-release-ebpf-ctest-20261226.txt),
[ASan+UBSan](local-sanitizer-ctest-20261226.txt).

The [final unsigned reproducible evidence bundle](local-preflight-bundle-20261226/)
contains the actual raw JSON, verified JSON, Markdown, CSV status tables and
unsigned SHA-256 manifest. The CSV numeric tables are header-only because
there are no valid measured pairs. The earlier
[preflight JSON](local-preflight-20261226.json) and
[verified report](local-preflight-verified-20261226.json) are separately retained
historical local checkpoints of the earlier code; do not pool their results.

## Engineering improvements

- Incremental diagnostic Probe reconciliation retains still-requested links,
  keeps independent bounded retry schedules, fixes perf FD/link ownership,
  and detaches on normal/cooperative Worker shutdown.
- BPF and per-CPU map ABI is checked; snapshot iteration, lookup scratch
  space, stack materialization and Top 20 selection are bounded.
  Counter overflow, invalid stack IDs, impossible block tuples and
  incomplete map reads fail closed rather than emit fake valid evidence.
- The state machine resets stale escalation streaks, retains recovery
  hysteresis and lets expensive Scheduler intent go after the cooldown
  window when the anomaly is only intermediate.
- CPU and SoftIRQ mmap reads validate bounded record prefixes, canonical CPU
  identities and consistent best-effort duplicate copies; no kernel sequence
  counter is claimed. Per-CPU baselines, cumulative sums and rate arithmetic
  reject invalid timestamps, wraparound and topology changes.
- Both network modes share a bounded transactional procfs parser and identity
  baseline tracker. eBPF reads network error counters once per cycle, checks
  actual map layout, primes expected interface keys and rejects missing or
  overflowing counters. TC attach/rollback releases only exact owned filters,
  never deletes shared clsact qdiscs, and the experiment stops on uncertain
  cleanup.
- Manager excludes explicitly unavailable or failed diagnostic evidence,
  nonfinite/invalid values, empty stacks, and order-dependent TCP candidates.
  Cumulative counts and stack-context attribution are documented without
  interpreting them as precise rates or proof of a root cause.
- The same-binary paired experiment records actual Worker ticks/RSS pages,
  owned load CPU exposure, validated probe/link lifecycle, terminal RPC
  outcomes and before/after artifact hashes. The independent verifier
  rejects low actual sample/RPC coverage, unequal work and failed attachments.
- Optional whole-host-visible procfs CPU context and cgroup count/limit
  context are measured separately; they do not isolate BPF execution cost.
  Evidence can be reproduced from frozen source bytes and exported as
  spreadsheet-ready verified tables.

## Limits and next real measurement

The isolated cloud Linux environment has no effective capabilities, no
`/sys/kernel/btf/vmlinux` file, and lacks both KernScope CPU and SoftIRQ
character devices. The actual preflight therefore started no Worker,
Manager or workload. Real kernel attach/detach, control versus adaptive
Worker CPU/RSS and host context must run on a dedicated authorized Linux
host using the hosted workflow or README command.

No CPU/RSS reduction, production throughput, cross-host performance or kernel
verifier/attachment claim is made from these tests. A queued workflow with
no allocated runner is not a passing test. The historical December 12/13
revision benchmark remains distinct; some prior fixes were explicitly
ported with provenance, not passed off as new live measurements.

## First actual hosted trial (separate from the local preflight)

Run [51824387942](https://github.com/Chenyu2046/MonitorSystem/actions/runs/51824387942)
compiled and loaded the real standard probes in the runner host, passing the
privileged lifecycle test. The accompanying
[normal and sanitizer workflow](https://github.com/Chenyu2046/MonitorSystem/actions/runs/51824387945)
passed all four jobs. The subsequent isolated trial rejected all six arms:
adaptive arms could not confirm attachments during load; always-on arms
could not confirm attachments during warm-up. The independent report/bundle
reproduced successfully with 0/3 valid pairs; no savings result is published.

The host-versus-isolated behavior is consistent with a namespace prerequisite
issue: [iproute2 implementation](https://github.com/iproute2/iproute2/blob/main/lib/namespace.c)
creates a mount namespace and remounts sysfs for `ip netns exec`, while
[libbpf](https://github.com/libbpf/libbpf/blob/v1.3.0/src/libbpf.c) uses tracefs
event IDs for tracepoint attachment. The lab entrypoint now enters only the
network namespace with `nsenter --net`, checks the isolated device set,
tracepoint IDs and BTF, and runs the real attach regression in that identical
context before beginning an A/B. Safe per-probe errno summaries are emitted
for invalid arms. This environment correction needs a new hosted run; it does
not change the policy or validity criteria to force successful measurements.
