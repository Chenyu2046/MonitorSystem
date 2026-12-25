// SPDX-License-Identifier: GPL-2.0
/**
 * @file tcp_diag.bpf.c
 * @brief 按 hook 执行上下文的 TGID/PID 聚合 tcp_retransmit_skb 事件次数。
 *
 * TCP 超时路径也会触发该 hook，当前执行者可能是软中断/内核线程，不一定
 * 是 socket 的拥有者。这里统计 tracepoint 次数，而非精确的 TCP 报文段数。
 * 用户态按 per-CPU value 汇总；不负责网络吞吐，也不改变 TCP 行为。
 */

#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include "percpu_sample.h"

struct tcp_diag_key {
    /* TGID/PID 来自当前执行上下文，不表示 socket 所属进程。 */
    __u32 tgid;
    __u32 pid;
};

struct tcp_diag_value {
    __u64 retransmissions;
};

struct {
    __uint(type, BPF_MAP_TYPE_LRU_PERCPU_HASH);
    __uint(max_entries, 1024);
    __type(key, struct tcp_diag_key);
    __type(value, struct tcp_diag_value);
} tcp_diag_map SEC(".maps");

SEC("tracepoint/tcp/tcp_retransmit_skb")
int trace_tcp_retransmit(void *ctx) {
    /* tracepoint 每发生一次 TCP 重传触发；ctx 当前只用于匹配 hook 签名。 */
    (void)ctx;
    const __u64 pid_tgid = bpf_get_current_pid_tgid();
    const struct tcp_diag_key key = {
        .tgid = pid_tgid >> 32,
        .pid = (__u32)pid_tgid,
    };
    struct tcp_diag_value initial = {.retransmissions = 1};
    struct tcp_diag_value *value =
        lookup_or_insert_sample(&tcp_diag_map, &key, &initial);
    if (value) {
        value->retransmissions++;
    }
    return 0;
}

char LICENSE[] SEC("license") = "GPL";
