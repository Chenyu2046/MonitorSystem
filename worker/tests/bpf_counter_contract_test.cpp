// Exercise the actual insertion helper with a deterministic fake map. This
// tests event accounting on each return branch, not Linux BPF verifier/LRU
// behavior or the actual concurrency of a running kernel.
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string_view>

namespace {
enum { BPF_ANY = 0, BPF_NOEXIST = 1 };
struct Counters {
  std::uint64_t first;
  std::uint64_t second;
};
struct FakeMap {
  bool present = false;
  bool insert_fails = false;
  bool race_winner = false;
  Counters value{};
  int lookup_calls = 0;
  int update_calls = 0;
  int last_flags = -1;
};

void* bpf_map_lookup_elem(void* raw, const void*) {
  auto& map = *static_cast<FakeMap*>(raw);
  ++map.lookup_calls;
  return map.present ? &map.value : nullptr;
}

long bpf_map_update_elem(void* raw, const void*, const void* initial,
                         int flags) {
  auto& map = *static_cast<FakeMap*>(raw);
  ++map.update_calls;
  map.last_flags = flags;
  if (map.race_winner) {
    // The initial lookup missed, but a counter is present by update time.
    map.present = true;
    map.value = {3, 7};
  }
  if (map.present && flags == BPF_NOEXIST)
    return -1;
  if (map.insert_fails)
    return -1;
  map.present = true;
  map.value = *static_cast<const Counters*>(initial);
  return 0;
}

#ifndef __always_inline
#define __always_inline inline
#endif
#include "../src/ebpf/percpu_sample.h"

void Check(bool ok, std::string_view msg) {
  if (!ok) {
    std::cerr << msg << '\n';
    std::exit(1);
  }
}

void Count(FakeMap& map, Counters delta) {
  const std::uint32_t key = 42;
  auto* value =
      static_cast<Counters*>(lookup_or_insert_sample(&map, &key, &delta));
  if (value) {
    value->first += delta.first;
    value->second += delta.second;
  }
}

void TestExistingSample() {
  FakeMap map;
  map.present = true;
  map.value = {8, 9};
  Count(map, {2, 1});
  Check(map.value.first == 10 && map.value.second == 10,
        "existing slot must accumulate, not replace");
  Check(map.lookup_calls == 1 && map.update_calls == 0,
        "existing slot uses one lookup, no map update");
}

void TestMissInsertionCountsExactlyOnce() {
  FakeMap map;
  Count(map, {2, 1});
  Check(map.present && map.value.first == 2 && map.value.second == 1,
        "insert must not double count the initial event");
  Check(map.lookup_calls == 1 && map.update_calls == 1 &&
            map.last_flags == BPF_NOEXIST,
        "miss attempts one insert without replacement");
}

void TestStaleMissRetainsWinner() {
  FakeMap map;
  map.race_winner = true;
  Count(map, {2, 1});
  Check(map.value.first == 5 && map.value.second == 8,
        "stale miss must preserve and accumulate the newly populated slot");
  Check(map.lookup_calls == 2 && map.update_calls == 1 &&
            map.last_flags == BPF_NOEXIST,
        "failed insert performs exactly one fresh lookup");
}

void TestNoEntryAfterInsertFailure() {
  FakeMap map;
  map.insert_fails = true;
  Count(map, {2, 1});
  Check(!map.present, "allocation failure cannot invent a sample");
  Check(map.lookup_calls == 2 && map.update_calls == 1,
        "failure recovery must be bounded");
}
}  // namespace

int main() {
  TestExistingSample();
  TestMissInsertionCountsExactlyOnce();
  TestStaleMissRetainsWinner();
  TestNoEntryAfterInsertFailure();
  std::cout << "BPF per-CPU sample helper contract cases passed\n";
}
