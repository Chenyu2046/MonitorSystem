#pragma once

/*
 * Normal Linux block request operations use the lower 8 bits of cmd_flags.
 * Exact read/write opcodes are 0/1. The direction bit alone is not a reliable
 * read/write classification for flush/discard or other non-data operations.
 * Unknown operations contribute only to total completed-request statistics.
 */
#define BLOCK_IO_OPERATION_MASK 0xffu
#define BLOCK_IO_READ_OP 0u
#define BLOCK_IO_WRITE_OP 1u
#define BLOCK_IO_UNKNOWN_OP 0xffffffffu

static __always_inline __u32 block_io_decode_op(__u32 cmd_flags, int flags_ok)
{
    return flags_ok ? cmd_flags & BLOCK_IO_OPERATION_MASK : BLOCK_IO_UNKNOWN_OP;
}

/* Keep this ABI aligned with ProbeController's per-CPU block map reader. */
struct block_io_stats {
    __u64 count;
    __u64 read_count;
    __u64 write_count;
    __u64 total_latency_ns;
    __u64 max_latency_ns;
};

static __always_inline void block_io_record_sample(struct block_io_stats *stats,
                                                     __u64 latency_ns, __u32 op)
{
    stats->count++;
    stats->total_latency_ns += latency_ns;
    if (latency_ns > stats->max_latency_ns)
        stats->max_latency_ns = latency_ns;
    if (op == BLOCK_IO_READ_OP)
        stats->read_count++;
    else if (op == BLOCK_IO_WRITE_OP)
        stats->write_count++;
}
