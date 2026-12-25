// SPDX-License-Identifier: GPL-2.0
/**
 * @file block_io_diag.bpf.c
 * @brief block_rq_issue/complete 事件之间的块 I/O 延迟聚合程序。
 *
 * issue 阶段按 request 指针保存时间戳、PID 和操作类型，仅最终 complete
 * 计算纳秒延迟并写入 per-CPU stats。重新 issue 会刷新起始时间，因此度量
 * 是最后一次 issue 到终结的时延，不是排队时间或全链路时延。用户态把
 * CPU value 汇总成总次数、平均和最大延迟；普通读写为总次数的两个子集。
 * 这是诊断证据，不是普通 /proc/diskstats 概览。
 */

#include "vmlinux.h"
#include <bpf/bpf_core_read.h>
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>

#include "block_io_semantics.h"

struct block_io_key {
    /* request 指针在 issue/complete 之间标识同一个块请求。 */
    __u64 request;
};

struct block_io_start {
    /* 暂存请求开始时刻和发起线程，供完成事件计算延迟。 */
    __u64 timestamp_ns;
    __u32 pid;
    __u32 op;
};

struct {
    __uint(type, BPF_MAP_TYPE_LRU_HASH);
    __uint(max_entries, 4096);
    __type(key, struct block_io_key);
    __type(value, struct block_io_start);
} block_io_start_map SEC(".maps");

struct {
    __uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
    __uint(max_entries, 1);
    __type(key, __u32);
    __type(value, struct block_io_stats);
} block_io_stats_map SEC(".maps");

SEC("tp_btf/block_rq_issue")
int BPF_PROG(trace_block_issue, struct request *request) {
    /* block_rq_issue 在请求进入块层时触发，只记录轻量起始状态。 */
    if (!request) {
        return 0;
    }

    struct block_io_key key = {.request = (__u64)request};
    const __u64 timestamp_ns = bpf_ktime_get_ns();
    blk_opf_t cmd_flags = 0;
    const int flags_ok = BPF_CORE_READ_INTO(&cmd_flags, request, cmd_flags) == 0;
    struct block_io_start start = {
        .timestamp_ns = timestamp_ns,
        .pid = (__u32)bpf_get_current_pid_tgid(),
        .op = block_io_decode_op(cmd_flags, flags_ok),
    };
    bpf_map_update_elem(&block_io_start_map, &key, &start, BPF_ANY);
    return 0;
}

SEC("tp_btf/block_rq_complete")
int BPF_PROG(trace_block_complete, struct request *request,
             blk_status_t error, unsigned int nr_bytes) {
    /* block_rq_complete 可能报告部分完成；只有终结请求才闭合时间窗。
     * error 不参与读写分类，终结的失败请求仍计入完成数和耗时。 */
    (void)error;
    if (!request) {
        return 0;
    }

    struct block_io_key key = {.request = (__u64)request};
    struct block_io_start *start =
        bpf_map_lookup_elem(&block_io_start_map, &key);
    if (!start) {
        return 0;
    }

    const __u64 now = bpf_ktime_get_ns();
    struct bio *bio = 0;
    __u32 bytes_remaining = 0;
    // The v6.12 block layer emits this tracepoint before consuming the
    // completed bytes; see blk_update_request() and blk_rq_bytes():
    // https://github.com/torvalds/linux/blob/v6.12/block/blk-mq.c
    // https://github.com/torvalds/linux/blob/v6.12/include/linux/blk-mq.h
    if (BPF_CORE_READ_INTO(&bio, request, bio) != 0 ||
        BPF_CORE_READ_INTO(&bytes_remaining, request, __data_len) != 0 ||
        !block_io_completion_is_final(nr_bytes, bytes_remaining, bio != 0)) {
        // Keep the issue timestamp for the actual final completion.
        return 0;
    }
    const __u64 latency_ns = now - start->timestamp_ns;
    __u32 zero = 0;
    struct block_io_stats *stats =
        bpf_map_lookup_elem(&block_io_stats_map, &zero);
    if (stats) {
        block_io_record_sample(stats, latency_ns, start->op);
    }
    bpf_map_delete_elem(&block_io_start_map, &key);
    return 0;
}

char LICENSE[] SEC("license") = "GPL";
