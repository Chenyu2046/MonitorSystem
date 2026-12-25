#pragma once

#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <utility>
#include <vector>

namespace monitor::diagnostics::detail {

// Linux sysfs CPU-list format (e.g. "0-3,8,10-12"). A count is not a
// maximum CPU id. Expand only sorted, disjoint ranges and bound the number
// of IDs by the separately reported count of possible CPUs.
inline int ParseOnlineCpuList(std::string_view input, std::size_t max_cpus,
                              std::vector<int>* result) {
  if (!result || input.empty() || max_cpus == 0) return -EINVAL;
  std::vector<int> cpus;
  std::size_t pos = 0;
  auto parse_id = [&](int* id) {
    if (pos == input.size() || input[pos] < '0' || input[pos] > '9') {
      return false;
    }
    const auto parsed = std::from_chars(input.data() + pos,
                                        input.data() + input.size(), *id);
    if (parsed.ec != std::errc{} || *id < 0) return false;
    pos = static_cast<std::size_t>(parsed.ptr - input.data());
    return true;
  };
  while (pos < input.size()) {
    int first = 0;
    if (!parse_id(&first)) return -EINVAL;
    int last = first;
    if (pos < input.size() && input[pos] == '-') {
      ++pos;
      if (!parse_id(&last) || last < first) return -EINVAL;
    }
    if (!cpus.empty() && first <= cpus.back()) return -EINVAL;
    const std::uint64_t count = static_cast<std::uint64_t>(last) - first + 1;
    if (count > max_cpus - cpus.size()) return -E2BIG;
    for (std::uint64_t i = 0; i < count; ++i) {
      cpus.push_back(static_cast<int>(static_cast<std::uint64_t>(first) + i));
    }
    if (pos == input.size()) break;
    if (input[pos++] != ',' || pos == input.size()) return -EINVAL;
  }
  *result = std::move(cpus);
  return 0;
}

}  // namespace monitor::diagnostics::detail
