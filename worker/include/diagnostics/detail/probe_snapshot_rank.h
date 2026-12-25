#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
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

}  // namespace monitor::diagnostics::detail
