#!/usr/bin/env bash
# Entrypoint only for the authorized disposable hosted Linux lab. The caller
# enters its dedicated *network* namespace via nsenter, keeping the tracing
# and cgroup mount hierarchy (ip netns exec remounts /sys).
set -Eeuo pipefail
if (( $# < 4 )); then
  echo "usage: hosted_netns_lab.sh <live-regression> <bpf-dir> <runner-script> <runner-options...>" >&2
  exit 2
fi
regression="$1"
bpf_dir="$2"
runner="$3"
shift 3

# Refuse to run if the Worker could touch an unexpected network device.
test "$(ip -o link show | wc -l)" -eq 2
ip -o link show dev lo >/dev/null
ip -o link show dev probe-test0 >/dev/null

# libbpf's tracepoint attach resolves event IDs through tracefs (or its legacy
# debugfs location). The exact same context must have these prerequisite IDs
# and real attachment regression success before a measured arm can begin.
trace_root=/sys/kernel/tracing
if ! test -r "$trace_root/events/tcp/tcp_retransmit_skb/id"; then
  trace_root=/sys/kernel/debug/tracing
fi
for event in tcp/tcp_retransmit_skb sched/sched_switch sched/sched_wakeup sched/sched_wakeup_new; do
  test -r "$trace_root/events/$event/id"
done
test -r /sys/kernel/btf/vmlinux
echo "Confirmed tracepoint IDs and BTF in isolated network namespace; no global mounts changed."
"$regression" "$bpf_dir" fixed
exec python3 "$runner" "$@"
