#pragma once

#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "monitor/detail/net_dev_snapshot.h"

namespace monitor::detail {

// Layout shared with the four-u64 eBPF per-CPU traffic value.
struct NetTrafficCounters {
  std::uint64_t rcv_bytes = 0;
  std::uint64_t rcv_packets = 0;
  std::uint64_t snd_bytes = 0;
  std::uint64_t snd_packets = 0;
};
static_assert(sizeof(NetTrafficCounters) == 32, "network counter map ABI");

// Aggregate per-CPU map slots without wrapping an unsigned sum into a
// plausible low rate. Publish only if every field is representable.
inline bool AggregateNetTrafficCounters(
    const std::vector<NetTrafficCounters>& slots, NetTrafficCounters* out) {
  if (!out || slots.empty()) return false;
  NetTrafficCounters total{};
  const auto add = [](std::uint64_t* sum, std::uint64_t value) {
    if (value > std::numeric_limits<std::uint64_t>::max() - *sum) {
      return false;
    }
    *sum += value;
    return true;
  };
  for (const auto& slot : slots) {
    if (!add(&total.rcv_bytes, slot.rcv_bytes) ||
        !add(&total.rcv_packets, slot.rcv_packets) ||
        !add(&total.snd_bytes, slot.snd_bytes) ||
        !add(&total.snd_packets, slot.snd_packets)) return false;
  }
  *out = total;
  return true;
}

inline NetTrafficCounters TrafficCounters(const NetRawSample& sample) {
  return {sample.rcv_bytes, sample.rcv_packets, sample.snd_bytes,
          sample.snd_packets};
}

struct NetTrafficRates {
  // Protobuf NetInfo rate fields are float; reject results that overflow
  // the actual wire type even when a wider intermediate is finite.
  float rcv_kib_per_second = 0;
  float rcv_packets_per_second = 0;
  float snd_kib_per_second = 0;
  float snd_packets_per_second = 0;
};

inline bool ComputeNetworkRates(const NetTrafficCounters& current,
                                const NetTrafficCounters& previous,
                                double seconds, NetTrafficRates* out) {
  if (!out || !(seconds > 0.0) || !std::isfinite(seconds) ||
      current.rcv_bytes < previous.rcv_bytes ||
      current.rcv_packets < previous.rcv_packets ||
      current.snd_bytes < previous.snd_bytes ||
      current.snd_packets < previous.snd_packets) {
    return false;
  }
  // Preserve integer delta precision even when cumulative counters exceed
  // binary64 integer precision. Convert only the difference, not operands.
  const double values[] = {
      (current.rcv_bytes - previous.rcv_bytes) / 1024.0 / seconds,
      static_cast<double>(current.rcv_packets - previous.rcv_packets) / seconds,
      (current.snd_bytes - previous.snd_bytes) / 1024.0 / seconds,
      static_cast<double>(current.snd_packets - previous.snd_packets) / seconds};
  for (const double value : values) {
    if (!std::isfinite(value) || value > std::numeric_limits<float>::max()) {
      return false;
    }
  }
  *out = {static_cast<float>(values[0]), static_cast<float>(values[1]),
          static_cast<float>(values[2]), static_cast<float>(values[3])};
  return true;
}

struct NetInterfaceSample {
  std::uint32_t ifindex = 0;
  NetRawSample sample;
};

struct NetRateSample {
  NetRawSample sample;
  NetTrafficRates rates;
};

enum class NetRateStatus { kReady, kNotReady, kError };

// All interfaces share one sample timestamp for a cycle; no partial rate
// report. On a valid input, replace baselines with precisely the observed
// set, removing departed devices. Newly seen or renamed interfaces and
// counter resets require a fresh baseline (no fabricated zero-rate sample).
class NetworkRateTracker {
 public:
  using Clock = std::chrono::steady_clock;

  NetRateStatus Update(const std::vector<NetInterfaceSample>& current,
                       Clock::time_point now,
                       std::vector<NetRateSample>* out) {
    if (!out || current.empty()) return NetRateStatus::kError;
    std::unordered_map<std::uint32_t, Baseline> next;
    std::unordered_set<std::string> names;
    std::vector<NetRateSample> rates;
    next.reserve(current.size());
    names.reserve(current.size());
    rates.reserve(current.size());
    bool ready = true;
    for (const auto& row : current) {
      if (row.ifindex == 0 || row.sample.name.empty() ||
          !names.insert(row.sample.name).second) return NetRateStatus::kError;
      const auto counters = TrafficCounters(row.sample);
      if (!next.emplace(row.ifindex,
                        Baseline{row.sample.name, counters, now}).second) {
        return NetRateStatus::kError;
      }
      const auto found = baselines_.find(row.ifindex);
      NetTrafficRates result{};
      if (found == baselines_.end() || found->second.name != row.sample.name ||
          now <= found->second.timestamp ||
          !ComputeNetworkRates(
              counters, found->second.counters,
              std::chrono::duration<double>(now - found->second.timestamp)
                  .count(),
              &result)) {
        ready = false;
      } else {
        rates.push_back({row.sample, result});
      }
    }
    baselines_ = std::move(next);
    if (!ready) return NetRateStatus::kNotReady;
    *out = std::move(rates);
    return NetRateStatus::kReady;
  }

  void Clear() { baselines_.clear(); }

 private:
  struct Baseline {
    std::string name;
    NetTrafficCounters counters;
    Clock::time_point timestamp;
  };
  std::unordered_map<std::uint32_t, Baseline> baselines_;
};

}  // namespace monitor::detail
