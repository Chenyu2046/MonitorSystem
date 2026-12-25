#include <cassert>
#include <cmath>
#include <cstdint>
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

}  // namespace

int main() {
  TestSoftIrqRatesRetainIntegerPrecision();
  TestInvalidIntervalDoesNotPublishRates();
  TestLateCounterResetAndOverflowAreAtomic();
  return 0;
}
