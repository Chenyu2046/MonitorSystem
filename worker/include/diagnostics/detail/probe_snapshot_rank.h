#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <tuple>
#include <vector>

#include "diagnostics/diagnostic_snapshot.h"

namespace monitor::diagnostics::detail {

constexpr std::size_t kDiagnosisTopCount = 20;

// Represent the exact sum of two uint64_t counters as carry + low word.
// Unsigned arithmetic wraps by definition, but the carry restores ordering.
inline std::pair<bool, std::uint64_t> WidePairSum(std::uint64_t first,
                                                std::uint64_t second) {
  const auto low = first + second;
  return {low < first, low};
}

inline bool SchedulerRanksBefore(const SchedulerDiagnosticSample& left,
                                  const SchedulerDiagnosticSample& right) {
  const auto left_total = WidePairSum(left.switches, left.wakeups);
  const auto right_total = WidePairSum(right.switches, right.wakeups);
  if (left_total != right_total) return left_total > right_total;
  return left.pid < right.pid;
}

inline bool OnCpuRanksBefore(const OnCpuProfileSample& left,
                              const OnCpuProfileSample& right) {
  if (left.samples != right.samples) return left.samples > right.samples;
  return std::tie(left.tgid, left.pid, left.user_stack_id, left.kernel_stack_id) <
         std::tie(right.tgid, right.pid, right.user_stack_id, right.kernel_stack_id);
}

inline bool OffCpuRanksBefore(const OffCpuProfileSample& left,
                               const OffCpuProfileSample& right) {
  if (left.total_duration_ns != right.total_duration_ns) {
    return left.total_duration_ns > right.total_duration_ns;
  }
  if (left.samples != right.samples) return left.samples > right.samples;
  return std::tie(left.pid, left.kernel_stack_id) <
         std::tie(right.pid, right.kernel_stack_id);
}

// BPF hash iteration order is unspecified. Select the same bounded set
// independent of iteration order, and avoid a full sort for large maps.
template <typename Sample, typename Compare>
void KeepTopDiagnostics(std::vector<Sample>* samples, Compare compare,
                        std::size_t limit = kDiagnosisTopCount) {
  const auto size = std::min(samples->size(), limit);
  if (size == 0) {
    samples->clear();
    return;
  }
  std::partial_sort(samples->begin(), samples->begin() + size,
                    samples->end(), compare);
  samples->resize(size);
}

// Resolve stacks only after selecting the top records that will actually
// cross the Worker protobuf boundary. The caller stages each probe's data,
// discarding all of its records on any materialization failure.
template <typename Sample, typename Compare, typename Materialize>
int MaterializeProfileTop(std::vector<Sample>* samples, Compare compare,
                          Materialize materialize,
                          std::size_t limit = kDiagnosisTopCount) {
  KeepTopDiagnostics(samples, compare, limit);
  for (auto& sample : *samples) {
    const int error = materialize(sample);
    if (error) return error;
  }
  return 0;
}

}  // namespace monitor::diagnostics::detail
