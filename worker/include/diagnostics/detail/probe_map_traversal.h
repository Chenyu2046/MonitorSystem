#pragma once

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <set>
#include <type_traits>

namespace monitor::diagnostics::detail {

// A live LRU hash may evict the previous cursor, restarting iteration at
// its first key. Bound traversal and reject duplicates rather than returning
// a misleading partial or double-counted diagnostic snapshot. Hooks use
// zero for success and negative errno on failure; ENOENT is end-of-map only
// for next(), while ENOENT from read() means concurrent mutation.
template <typename Key, typename Next, typename Read>
int TraverseBoundedHash(std::size_t max_entries, Next next, Read read) {
  static_assert(std::is_trivially_copyable<Key>::value,
                "BPF map keys are plain byte layouts");
  using Bytes = std::array<unsigned char, sizeof(Key)>;
  std::set<Bytes> seen;
  Key cursor{};
  Key candidate{};
  const Key* previous = nullptr;
  for (;;) {
    const int next_error = next(previous, &candidate);
    if (next_error == -ENOENT) return 0;
    if (next_error) return next_error;
    if (seen.size() >= max_entries) return -EAGAIN;

    Bytes bytes{};
    std::memcpy(bytes.data(), &candidate, sizeof(Key));
    if (!seen.insert(bytes).second) return -EAGAIN;

    const int read_error = read(candidate);
    if (read_error) return read_error == -ENOENT ? -EAGAIN : read_error;
    // Preserve exact kernel key bytes (including layout padding).
    std::memcpy(&cursor, &candidate, sizeof(Key));
    previous = &cursor;
  }
}

}  // namespace monitor::diagnostics::detail
