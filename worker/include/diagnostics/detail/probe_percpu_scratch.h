#pragma once

#include <cerrno>
#include <cstddef>
#include <new>
#include <stdexcept>
#include <vector>

namespace monitor::diagnostics::detail {

// Bound user-space lookup scratch even if the CPU topology or a map's
// metadata is unexpectedly large. Do not cap the actual lookup buffer to a
// smaller CPU count: libbpf's per-CPU ABI requires every possible CPU slot.
constexpr std::size_t kMaxProbeCpuSlots = 65536;
constexpr std::size_t kMaxProbeScratchBytes = 8 * 1024 * 1024;

inline int ValidatePerCpuScratch(int possible_cpus, std::size_t value_stride) {
  if (possible_cpus <= 0) return possible_cpus < 0 ? possible_cpus : -EINVAL;
  if (value_stride == 0 || value_stride % 8 != 0) return -EINVAL;
  const auto cpus = static_cast<std::size_t>(possible_cpus);
  if (cpus > kMaxProbeCpuSlots || cpus > kMaxProbeScratchBytes / value_stride) {
    return -E2BIG;
  }
  return 0;
}

template <typename Value>
int AllocatePerCpuScratch(int possible_cpus, std::vector<Value>* output) {
  static_assert(sizeof(Value) % 8 == 0, "BPF per-CPU stride");
  if (!output) return -EINVAL;
  const int error = ValidatePerCpuScratch(possible_cpus, sizeof(Value));
  if (error) return error;
  const auto count = static_cast<std::size_t>(possible_cpus);
  if (count > output->max_size()) return -E2BIG;
  try {
    output->resize(count);
  } catch (const std::bad_alloc&) {
    return -ENOMEM;
  } catch (const std::length_error&) {
    return -E2BIG;
  }
  return 0;
}

}  // namespace monitor::diagnostics::detail
