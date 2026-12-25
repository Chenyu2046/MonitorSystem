#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <chrono>
#include <limits>

#include "monitor/cpu_softirq_monitor.h"

namespace {

using monitor::cpu_softirq_detail::ComputeRates;
using monitor::cpu_softirq_detail::Counters;
using monitor::cpu_softirq_detail::Rates;

void TestSoftIrqRatesRetainIntegerPrecision() {
  Counters previous{};
  previous.fill(1ULL << 55);
  auto current = previous;
  current[2] += 3;
  current[3] += 5;
  Rates rates{};
  assert(ComputeRates(current, previous, 2.0, &rates));
  assert(rates[2] == 1.5 && rates[3] == 2.5);
  assert(rates[0] == 0.0 && rates[9] == 0.0);
}

void TestInvalidIntervalDoesNotPublishRates() {
  Counters previous{};
  auto current = previous;
  current.fill(10);
  Rates rates{};
  rates.fill(99);
  const auto original = rates;
  for (const double seconds : {0.0, -1.0,
                               std::numeric_limits<double>::quiet_NaN(),
                               std::numeric_limits<double>::infinity(),
                               -std::numeric_limits<double>::infinity(),
                               1e-100}) {
    assert(!ComputeRates(current, previous, seconds, &rates));
    assert(rates == original);
  }
  assert(!ComputeRates(current, previous, 1.0, nullptr));
  assert(ComputeRates(previous, previous, 1.0, &rates));
  for (const double rate : rates) assert(rate == 0.0);
}

void TestLateCounterResetAndOverflowAreAtomic() {
  Counters previous{};
  previous.fill(100);
  auto current = previous;
  current[0] += 20;
  current[9] -= 1;
  Rates rates{};
  rates.fill(123);
  const auto original = rates;
  assert(!ComputeRates(current, previous, 1.0, &rates));
  assert(rates == original);

  current[9] = std::numeric_limits<std::uint64_t>::max();
  assert(!ComputeRates(current, previous, 1e-24, &rates));
  assert(rates == original);  // earlier finite terms weren't committed
}

monitor::cpu_mmap_detail::NamedCpuRecord<softirq_stat> RawSoftIrq(
    const char* name, std::uint64_t tx, std::uint64_t rx) {
  softirq_stat raw{};
  std::strncpy(raw.cpu_name, name, sizeof(raw.cpu_name) - 1);
  raw.net_tx = tx;
  raw.net_rx = rx;
  return {name, raw};
}

void TestSoftIrqSamplerTopologyAndTiming() {
  using monitor::CollectStatus;
  using monitor::cpu_softirq_detail::SoftIrqSampler;
  using namespace std::chrono_literals;
  const auto start = SoftIrqSampler::Clock::time_point{};
  SoftIrqSampler sampler;
  monitor::proto::MonitorInfo message;
  assert(sampler.Observe({RawSoftIrq("cpu0", 100, 200),
                          RawSoftIrq("cpu1", 200, 400)},
                          start, &message) == CollectStatus::kNotReady);
  assert(message.soft_irq_size() == 0);
  assert(sampler.Observe({RawSoftIrq("cpu1", 204, 410),
                          RawSoftIrq("cpu0", 102, 206)},
                          start + 2s, &message) == CollectStatus::kOk);
  assert(message.soft_irq_size() == 2);
  assert(message.soft_irq(0).cpu() == "cpu1");
  assert(message.soft_irq(0).net_tx() == 2.0f);
  assert(message.soft_irq(0).net_rx() == 5.0f);
  assert(message.soft_irq(1).net_rx() == 3.0f);
  message.Clear();

  // Remove and reinsert cpu1; no stale counter/time from its old observation.
  assert(sampler.Observe({RawSoftIrq("cpu0", 108, 208)},
                          start + 4s, &message) == CollectStatus::kNotReady);
  assert(message.soft_irq_size() == 0);
  assert(sampler.Observe({RawSoftIrq("cpu0", 109, 209)},
                          start + 5s, &message) == CollectStatus::kOk);
  assert(message.soft_irq_size() == 1);
  message.Clear();
  assert(sampler.Observe({RawSoftIrq("cpu0", 110, 210),
                          RawSoftIrq("cpu1", 300, 500)},
                          start + 6s, &message) == CollectStatus::kNotReady);
  assert(message.soft_irq_size() == 0);
  assert(sampler.Observe({RawSoftIrq("cpu0", 113, 215),
                          RawSoftIrq("cpu1", 302, 504)},
                          start + 7s, &message) == CollectStatus::kOk);
  assert(message.soft_irq(1).net_rx() == 4.0f);
  message.Clear();

  // Counter reset in one CPU prevents a partial protobuf, then rebaselines.
  assert(sampler.Observe({RawSoftIrq("cpu0", 10, 100),
                          RawSoftIrq("cpu1", 304, 508)},
                          start + 8s, &message) == CollectStatus::kNotReady);
  assert(message.soft_irq_size() == 0);
  assert(sampler.Observe({RawSoftIrq("cpu0", 14, 104),
                          RawSoftIrq("cpu1", 308, 512)},
                          start + 10s, &message) == CollectStatus::kOk);
  assert(message.soft_irq(0).net_tx() == 2.0f);
  message.Clear();

  // Nonadvancing clock resets continuity; next valid copy must warm up.
  assert(sampler.Observe({RawSoftIrq("cpu0", 15, 105),
                          RawSoftIrq("cpu1", 309, 513)},
                          start + 10s, &message) == CollectStatus::kNotReady);
  assert(sampler.Observe({RawSoftIrq("cpu0", 17, 107),
                          RawSoftIrq("cpu1", 311, 515)},
                          start + 11s, &message) == CollectStatus::kNotReady);
  assert(message.soft_irq_size() == 0);
  // A truly observed zero interval counter delta is still valid.
  assert(sampler.Observe({RawSoftIrq("cpu0", 17, 107),
                          RawSoftIrq("cpu1", 311, 515)},
                          start + 12s, &message) == CollectStatus::kOk);
  assert(message.soft_irq(0).net_rx() == 0.0f);
}

void TestBackwardSoftIrqClockAndMalformedTopologyReset() {
  using monitor::CollectStatus;
  using monitor::cpu_softirq_detail::SoftIrqSampler;
  using namespace std::chrono_literals;
  const auto start = SoftIrqSampler::Clock::time_point{};
  SoftIrqSampler sampler;
  monitor::proto::MonitorInfo message;
  assert(sampler.Observe({RawSoftIrq("cpu0", 100, 100)},
                         start + 10s, &message) == CollectStatus::kNotReady);
  assert(sampler.Observe({RawSoftIrq("cpu0", 110, 110)},
                         start + 9s, &message) == CollectStatus::kNotReady);
  assert(sampler.Observe({RawSoftIrq("cpu0", 120, 120)},
                         start + 11s, &message) == CollectStatus::kNotReady);
  assert(message.soft_irq_size() == 0);
  assert(sampler.Observe({RawSoftIrq("cpu0", 130, 130),
                          RawSoftIrq("cpu0", 140, 140)},
                         start + 12s, &message) == CollectStatus::kError);
  assert(sampler.Observe({RawSoftIrq("cpu0", 140, 140)},
                         start + 13s, &message) == CollectStatus::kNotReady);
  assert(message.soft_irq_size() == 0);
  assert(sampler.Observe({RawSoftIrq("cpu0", 150, 150)},
                         start + 14s, &message) == CollectStatus::kOk);
  assert(message.soft_irq(0).net_rx() == 10.0f);
}

void TestSoftIrqMmapPrefixRejectsDuplicateNames() {
  using namespace monitor::cpu_mmap_detail;
  std::vector<NamedCpuRecord<softirq_stat>> output;
  const auto duplicate = [](std::size_t index) {
    return index < 2 ? RawSoftIrq("cpu0", 1, 2).raw : softirq_stat{};
  };
  assert(ReadStableCpuSnapshot<softirq_stat>(duplicate, &output) ==
         monitor::CollectStatus::kError);
  assert(output.empty());
  const auto valid = [](std::size_t index) {
    return index == 0 ? RawSoftIrq("cpu7", 1, 2).raw : softirq_stat{};
  };
  assert(ReadStableCpuSnapshot<softirq_stat>(valid, &output) ==
         monitor::CollectStatus::kOk);
  assert(output.size() == 1 && output[0].name == "cpu7");
  assert(output[0].raw.net_rx == 2);
}

}  // namespace

int main() {
  TestSoftIrqRatesRetainIntegerPrecision();
  TestInvalidIntervalDoesNotPublishRates();
  TestLateCounterResetAndOverflowAreAtomic();
  TestSoftIrqSamplerTopologyAndTiming();
  TestSoftIrqMmapPrefixRejectsDuplicateNames();
  TestBackwardSoftIrqClockAndMalformedTopologyReset();
  return 0;
}
