#pragma once

#include <cstdint>
#include <limits>

namespace monitor::diagnostics::detail {

// A valid kernel counter may individually fit uint64_t while the sum over
// all possible CPU slots does not. Reject overflow instead of publishing a
// silently wrapped, misleading diagnostic value. Do not modify on failure.
inline bool CheckedCounterAdd(std::uint64_t value, std::uint64_t* total) {
  if (value > std::numeric_limits<std::uint64_t>::max() - *total) return false;
  *total += value;
  return true;
}

// The live block stats map is copied while the kernel updates its counters.
// These are necessary invariants, not proof of an atomic snapshot. Reject
// an obviously torn or wrapped tuple (including an implausible average),
// but allow ordinary operation categories that are neither read nor write.
inline bool PlausibleBlockCounters(std::uint64_t count,
                                   std::uint64_t read_count,
                                   std::uint64_t write_count,
                                   std::uint64_t total_ns,
                                   std::uint64_t max_ns) {
  if (read_count > count || write_count > count - read_count) return false;
  if (count == 0) return total_ns == 0 && max_ns == 0;
  if (max_ns > total_ns) return false;
  if (max_ns == 0) return total_ns == 0;
  // total_ns <= count * max_ns without overflowing a product.
  const auto quotient = total_ns / max_ns;
  const auto remainder = total_ns % max_ns;
  return quotient < count || (quotient == count && remainder == 0);
}

}  // namespace monitor::diagnostics::detail
