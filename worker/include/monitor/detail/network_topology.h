#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "monitor/detail/network_rate_tracker.h"

namespace monitor::detail {

// Round-trip the current kernel name/index instead of reusing a cached
// name. A disappearing/renamed interface during resolution is unavailable.
inline std::uint32_t ResolveNetworkIfIndex(const std::string& name) {
  const auto index = if_nametoindex(name.c_str());
  char resolved[IFNAMSIZ]{};
  if (index == 0 || if_indextoname(index, resolved) == nullptr ||
      name != resolved) return 0;
  return index;
}

template <class Resolve>
bool ResolveNetDevInterfaces(const std::vector<NetRawSample>& samples,
                             Resolve&& resolve,
                             std::vector<NetInterfaceSample>* out) {
  if (!out) return false;
  std::vector<NetInterfaceSample> resolved;
  std::unordered_set<std::uint32_t> indexes;
  std::unordered_set<std::string> names;
  resolved.reserve(samples.size());
  for (const auto& sample : samples) {
    if (sample.name == "lo") continue;
    const auto index = resolve(sample.name);
    if (index == 0 || sample.name.empty() || !indexes.insert(index).second ||
        !names.insert(sample.name).second) return false;
    resolved.push_back({index, sample});
  }
  if (resolved.empty()) return false;
  *out = std::move(resolved);
  return true;
}

// Legacy TC filters bind to network devices at attach time. Without a
// hotplug subscription and reattachment, observed identity changes cannot
// be treated as a temporary missing sample: returning to an earlier set
// does not prove old filters still exist. Latch invalid until explicit Init.
class FixedNetworkTopology {
 public:
  bool Reset(const std::vector<NetInterfaceSample>& initial) {
    valid_ = BuildIdentityMap(initial, &expected_);
    return valid_;
  }

  bool Observe(const std::vector<NetInterfaceSample>& current) {
    if (!valid_) return false;
    IdentityMap observed;
    if (!BuildIdentityMap(current, &observed) || observed != expected_) {
      valid_ = false;
    }
    return valid_;
  }

  void Clear() {
    valid_ = false;
    expected_.clear();
  }

  void Invalidate() { valid_ = false; }
  bool Valid() const { return valid_; }

 private:
  using IdentityMap = std::unordered_map<std::uint32_t, std::string>;
  static bool BuildIdentityMap(const std::vector<NetInterfaceSample>& rows,
                               IdentityMap* out) {
    if (rows.empty()) return false;
    IdentityMap map;
    std::unordered_set<std::string> names;
    for (const auto& row : rows) {
      if (row.ifindex == 0 || row.sample.name.empty() ||
          !map.emplace(row.ifindex, row.sample.name).second ||
          !names.insert(row.sample.name).second) return false;
    }
    *out = std::move(map);
    return true;
  }
  IdentityMap expected_;
  bool valid_ = false;
};
}  // namespace monitor::detail
