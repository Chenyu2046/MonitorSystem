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

}  // namespace monitor::diagnostics::detail
