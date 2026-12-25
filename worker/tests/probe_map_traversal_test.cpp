#include "diagnostics/detail/probe_map_traversal.h"

#include <cerrno>
#include <cstdlib>
#include <iostream>
#include <vector>

using monitor::diagnostics::detail::TraverseBoundedHash;

#define REQUIRE(condition)                                             \
  do {                                                                  \
    if (!(condition)) {                                                 \
      std::cerr << "FAIL line " << __LINE__ << ": " << #condition << '\n'; \
      std::exit(1);                                                     \
    }                                                                   \
  } while (false)

namespace {

int Walk(const std::vector<int>& keys, std::size_t max_entries, int next_end,
         int read_error, int& next_calls, int& read_calls) {
  return TraverseBoundedHash<int>(
      max_entries,
      [&](const int* previous, int* candidate) {
        REQUIRE((previous == nullptr) == (next_calls == 0));
        if (previous) REQUIRE(*previous == keys[next_calls - 1]);
        const std::size_t current = next_calls++;
        if (current >= keys.size()) return next_end;
        *candidate = keys[current];
        return 0;
      },
      [&](const int& key) {
        REQUIRE(key == keys[read_calls]);
        ++read_calls;
        return read_error;
      });
}

}  // namespace

int main() {
  int next = 0;
  int read = 0;
  REQUIRE(Walk({}, 3, -ENOENT, 0, next, read) == 0);
  REQUIRE(next == 1 && read == 0);

  next = read = 0;
  REQUIRE(Walk({1, 2, 3}, 3, -ENOENT, 0, next, read) == 0);
  REQUIRE(next == 4 && read == 3);

  next = read = 0;
  REQUIRE(Walk({1, 2, 1, 3}, 5, -ENOENT, 0, next, read) == -EAGAIN);
  REQUIRE(next == 3 && read == 2);

  next = read = 0;
  REQUIRE(Walk({1, 2, 3, 4}, 3, -ENOENT, 0, next, read) == -EAGAIN);
  REQUIRE(next == 4 && read == 3);

  next = read = 0;
  REQUIRE(Walk({1}, 4, -EIO, 0, next, read) == -EIO);
  REQUIRE(next == 2 && read == 1);

  next = read = 0;
  REQUIRE(Walk({1}, 4, -ENOENT, -ENOENT, next, read) == -EAGAIN);
  REQUIRE(next == 1 && read == 1);

  next = read = 0;
  REQUIRE(Walk({1}, 4, -ENOENT, -EPERM, next, read) == -EPERM);
  REQUIRE(next == 1 && read == 1);
  std::cout << "PASS bounded hash traversal regressions (controlled callbacks)\n";
}
