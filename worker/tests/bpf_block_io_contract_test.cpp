// Run the same block-op classification and aggregate code used by the BPF
// producer. This host test verifies accounting semantics, not event delivery.
#include <cstddef>
#include <cstdlib>
#include <iostream>
#include <string_view>

#include <linux/types.h>

#ifndef __always_inline
#define __always_inline inline
#endif
#include "../src/ebpf/block_io_semantics.h"

namespace {
static_assert(sizeof(block_io_stats) == 40, "per-CPU block stats ABI");
static_assert(offsetof(block_io_stats, read_count) == 8, "read count ABI");
static_assert(offsetof(block_io_stats, max_latency_ns) == 32,
              "max latency ABI");

void Check(bool ok, std::string_view message) {
  if (!ok) {
    std::cerr << message << '\n';
    std::exit(1);
  }
}

void TestOnlyExactReadWriteOpsAreClassified() {
  block_io_stats stats{};
  // Other command flags occupy the higher bits; they must not affect op class.
  block_io_record_sample(&stats, 100, block_io_decode_op(0x100u, true));
  block_io_record_sample(&stats, 200, block_io_decode_op(0x401u, true));

  // Linux REQ_OP_FLUSH=2, DISCARD=3, ZONE_APPEND=7, WRITE_ZEROES=9
  // are not the ordinary request opcodes REQ_OP_READ=0 or REQ_OP_WRITE=1.
  for (const __u32 op : {2u, 3u, 7u, 9u}) {
    block_io_record_sample(&stats, 20, block_io_decode_op(op, true));
  }
  Check(stats.count == 6 && stats.read_count == 1 && stats.write_count == 1,
        "non-read/write requests must count only toward total");
  Check(stats.total_latency_ns == 380 && stats.max_latency_ns == 200,
        "non-read/write request latency contributes to total/max");
}

void TestUnknownFlagReadIsNotARead() {
  block_io_stats stats{};
  block_io_record_sample(&stats, 300, block_io_decode_op(0, false));
  Check(stats.count == 1 && stats.read_count == 0 && stats.write_count == 0,
        "failed CO-RE flag read cannot invent a read operation");
  Check(stats.total_latency_ns == 300 && stats.max_latency_ns == 300,
        "unknown operation contributes to latency denominator");
}
void TestPartialCompletionPreservesOriginalIssueWindow() {
  block_io_stats stats{};
  const __u64 issue_time_ns = 100;
  // Kernel invokes the completion hook before subtracting nr_bytes from
  // remaining size. Partial completion must not close the issue window.
  if (block_io_completion_is_final(4096, 8192, true))
    block_io_record_sample(&stats, 300 - issue_time_ns, BLOCK_IO_READ_OP);
  Check(stats.count == 0, "partial completion cannot count a request");

  if (block_io_completion_is_final(4096, 4096, true))
    block_io_record_sample(&stats, 700 - issue_time_ns, BLOCK_IO_READ_OP);
  Check(stats.count == 1 && stats.read_count == 1 &&
            stats.total_latency_ns == 600,
        "final completion counts one full issue-to-complete interval");

  Check(!block_io_completion_is_final(0, 4096, true),
        "zero-byte event with outstanding data is partial");
  Check(block_io_completion_is_final(0, 0, true),
        "zero-byte request with no outstanding data is final");
  Check(block_io_completion_is_final(0, 4096, false),
        "request without any bio is terminal");
}
}  // namespace

int main() {
  TestOnlyExactReadWriteOpsAreClassified();
  TestUnknownFlagReadIsNotARead();
  TestPartialCompletionPreservesOriginalIssueWindow();
  std::cout << "block I/O BPF accounting contract cases passed\n";
}
