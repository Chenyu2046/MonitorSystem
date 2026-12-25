#pragma once

#include <cerrno>
#include <cstddef>
#include <cstdint>

namespace monitor::diagnostics::detail {

struct ProbeMapSchema {
  std::uint32_t type = 0;
  std::size_t key_size = 0;
  std::size_t value_size = 0;
  std::uint32_t max_entries = 0;
};

inline int ValidateProbeMapSchema(const ProbeMapSchema& expected,
                                  const ProbeMapSchema& actual) {
  if (expected.type != actual.type || expected.key_size != actual.key_size ||
      expected.value_size != actual.value_size) {
    return -EPROTO;
  }
  if (actual.max_entries == 0 || actual.max_entries > expected.max_entries) {
    return -E2BIG;
  }
  return 0;
}

// Metadata in the loaded object and the kernel's own map info must agree
// exactly. The expected source limit is checked separately; this comparison
// prevents a reused or mismatched kernel map from changing buffer layout.
inline bool SameProbeMapSchema(const ProbeMapSchema& left,
                               const ProbeMapSchema& right) {
  return left.type == right.type && left.key_size == right.key_size &&
         left.value_size == right.value_size &&
         left.max_entries == right.max_entries;
}

}  // namespace monitor::diagnostics::detail
