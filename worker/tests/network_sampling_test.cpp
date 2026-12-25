// Host-side deterministic tests of the ordinary network metric contracts.
#include <cstdlib>
#include <iostream>
#include <limits>
#include <sstream>

#include "monitor/detail/network_topology.h"

namespace {
void Check(bool ok, const char* message) {
  if (!ok) {
    std::cerr << message << '\n';
    std::exit(1);
  }
}

constexpr const char* kHeader =
    "Inter-| Receive | Transmit\n"
    " face |bytes packets errs drop fifo frame compressed multicast"
    "|bytes packets errs drop fifo colls carrier compressed\n";
constexpr const char* kFields =
    " 1024 2 3 4 0 0 0 0 2048 5 6 7 0 0 0 0";

std::string Row(std::string name) {
  return name + ":" + kFields + "\n";
}

void TestSnapshotFieldsAndOrder() {
  std::istringstream source(std::string(kHeader) +
                            Row("  eth0") + Row("lo"));
  std::vector<monitor::NetRawSample> samples;
  Check(monitor::ReadNetDevSnapshot(source, &samples) && samples.size() == 2,
        "single stream should yield two rows in order");
  const auto& first = samples[0];
  Check(first.name == "eth0" && first.rcv_bytes == 1024 &&
            first.rcv_packets == 2 && first.err_in == 3 && first.drop_in == 4 &&
            first.snd_bytes == 2048 && first.snd_packets == 5 &&
            first.err_out == 6 && first.drop_out == 7,
        "network field mapping");
  Check(samples[1].name == "lo", "parser retains loopback for caller policy");
}

void TestStrictNumericBounds() {
  monitor::NetRawSample sample;
  Check(monitor::ParseNetDevLine(
            "eth0: 18446744073709551615 2 3 4 0 0 0 0 2048 5 6 7 0 0 0 0",
            &sample) &&
            sample.rcv_bytes == std::numeric_limits<std::uint64_t>::max(),
        "maximum uint64 is accepted without precision loss");
  Check(!monitor::ParseNetDevLine(
            "eth0: 18446744073709551616 2 3 4 0 0 0 0 2048 5 6 7 0 0 0 0",
            &sample),
        "overflow is rejected");
  Check(sample.rcv_bytes == std::numeric_limits<std::uint64_t>::max(),
        "failed parse does not alter previous output");
  Check(!monitor::ParseNetDevLine(
            "eth0: -1 2 3 4 0 0 0 0 2048 5 6 7 0 0 0 0", &sample),
        "negative counter rejected");
  Check(!monitor::ParseNetDevLine(Row("eth 0"), &sample),
        "whitespace in an interface name rejected");
  Check(!monitor::ParseNetDevLine(std::string("eth0:") + kFields + " 0",
                                  &sample),
        "seventeenth field rejected");
}

void TestMalformedSnapshotIsTransactional() {
  std::vector<monitor::NetRawSample> output(1);
  output[0].name = "unchanged";
  for (const auto& bad : {
           std::string(kHeader) + Row("eth0") + Row("eth0"),
           std::string(kHeader) + Row("eth0") + "eth1: 2 3\n",
           std::string(kHeader) + Row("eth0") + "eth1:" + std::string(1100, '0'),
           std::string("bad header\nbad header\n") + Row("eth0"),
           std::string(kHeader)}) {
    std::istringstream source(bad);
    Check(!monitor::ReadNetDevSnapshot(source, &output),
          "duplicate/malformed/truncated/bad-header snapshot rejected");
    Check(output.size() == 1 && output.front().name == "unchanged",
          "no partial output on snapshot error");
  }
}

void TestLastLineWithoutNewline() {
  std::istringstream source(std::string(kHeader) + "eth0:" + kFields);
  std::vector<monitor::NetRawSample> output;
  Check(monitor::ReadNetDevSnapshot(source, &output) &&
            output.size() == 1 && output.front().name == "eth0",
        "a complete final row need not have a newline");
}
void TestCheckedPerCpuAggregation() {
  using monitor::detail::AggregateNetTrafficCounters;
  using monitor::detail::NetTrafficCounters;
  NetTrafficCounters total{};
  Check(AggregateNetTrafficCounters(
            {{2, 3, 4, 5}, {}, {7, 8, 9, 10}}, &total) &&
            total.rcv_bytes == 9 && total.rcv_packets == 11 &&
            total.snd_bytes == 13 && total.snd_packets == 15,
        "sum across actual per-CPU values, including idle CPU");
  Check(AggregateNetTrafficCounters({{}, {}}, &total) &&
            total.rcv_bytes == 0 && total.snd_packets == 0,
        "actual all-zero slots are a valid idle measurement");
  total = {1, 2, 3, 4};
  constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
  for (const auto limits : {NetTrafficCounters{maximum, 0, 0, 0},
                            NetTrafficCounters{0, maximum, 0, 0},
                            NetTrafficCounters{0, 0, maximum, 0},
                            NetTrafficCounters{0, 0, 0, maximum}}) {
    Check(!AggregateNetTrafficCounters({limits, {1, 1, 1, 1}}, &total),
          "overflow in any aggregate field must reject sample");
    Check(total.rcv_bytes == 1 && total.rcv_packets == 2 &&
              total.snd_bytes == 3 && total.snd_packets == 4,
          "overflow cannot publish partial aggregate");
  }
  Check(!AggregateNetTrafficCounters({}, &total),
        "no CPU slots means unavailable, not a zero counter");
}

void TestRateArithmetic() {
  using monitor::detail::ComputeNetworkRates;
  using monitor::detail::NetTrafficCounters;
  using monitor::detail::NetTrafficRates;
  constexpr std::uint64_t large = 1ULL << 60;
  NetTrafficCounters previous{large, large, large, large};
  const NetTrafficCounters current{large + 1024, large + 1, large + 2048,
                                   large + 2};
  NetTrafficRates rates{};
  Check(ComputeNetworkRates(current, previous, 2.0, &rates) &&
            rates.rcv_kib_per_second == 0.5f &&
            rates.rcv_packets_per_second == 0.5f &&
            rates.snd_kib_per_second == 1.0f &&
            rates.snd_packets_per_second == 1.0f,
        "integer deltas preserve one-packet changes above 2^53");
  Check(ComputeNetworkRates(previous, previous, 1.0, &rates) &&
            rates.rcv_kib_per_second == 0 && rates.snd_packets_per_second == 0,
        "valid zero deltas are real idle measurements");
  Check(!ComputeNetworkRates(previous, current, 1.0, &rates),
        "counter rollback rejected");
  Check(!ComputeNetworkRates(current, previous, 0.0, &rates) &&
            !ComputeNetworkRates(current, previous, -1.0, &rates) &&
            !ComputeNetworkRates(current, previous,
                                 std::numeric_limits<double>::infinity(),
                                 &rates) &&
            !ComputeNetworkRates(current, previous,
                                 std::numeric_limits<double>::quiet_NaN(),
                                 &rates),
        "invalid sample interval rejected");
  Check(!ComputeNetworkRates(current, previous, 1e-40, &rates),
        "float wire-rate overflow rejected");
}

monitor::detail::NetInterfaceSample Interface(std::uint32_t index,
                                               std::string name,
                                               std::uint64_t bytes) {
  monitor::NetRawSample sample;
  sample.name = std::move(name);
  sample.rcv_bytes = bytes;
  sample.rcv_packets = bytes / 1024;
  return {index, std::move(sample)};
}

void TestBaselinesFollowNetworkIdentity() {
  using namespace std::chrono_literals;
  using monitor::detail::NetworkRateTracker;
  using monitor::detail::NetRateStatus;
  NetworkRateTracker tracker;
  const auto start = NetworkRateTracker::Clock::time_point{};
  std::vector<monitor::detail::NetRateSample> rates;
  Check(tracker.Update({Interface(2, "eth0", 1024)}, start, &rates) ==
            NetRateStatus::kNotReady,
        "first sample establishes baseline");
  Check(tracker.Update({Interface(2, "eth0", 2048)}, start + 1s, &rates) ==
            NetRateStatus::kReady && rates.size() == 1 &&
            rates[0].rates.rcv_kib_per_second == 1.0f,
        "stable identity computes rate");
  Check(tracker.Update({Interface(3, "eth0", 4096)}, start + 2s, &rates) ==
            NetRateStatus::kNotReady,
        "same name at new ifindex must rebaseline");
  Check(tracker.Update({Interface(2, "eth0", 8192)}, start + 3s, &rates) ==
            NetRateStatus::kNotReady,
        "departed ifindex has no reusable baseline");
  Check(tracker.Update({Interface(2, "rename0", 9000)}, start + 4s, &rates) ==
            NetRateStatus::kNotReady,
        "same ifindex under new name must rebaseline");
  Check(tracker.Update({Interface(2, "rename0", 3)}, start + 5s, &rates) ==
            NetRateStatus::kNotReady,
        "counter reset establishes new baseline");
}

void TestWholeCycleRatePublication() {
  using namespace std::chrono_literals;
  using monitor::detail::NetworkRateTracker;
  using monitor::detail::NetRateStatus;
  NetworkRateTracker tracker;
  const auto start = NetworkRateTracker::Clock::time_point{};
  std::vector<monitor::detail::NetRateSample> rates;
  tracker.Update({Interface(2, "eth0", 0)}, start, &rates);
  Check(tracker.Update({Interface(2, "eth0", 1024),
                        Interface(3, "eth1", 0)}, start + 1s, &rates) ==
            NetRateStatus::kNotReady && rates.empty(),
        "new interface suppresses incomplete cycle");
  Check(tracker.Update({Interface(2, "eth0", 2048),
                        Interface(3, "eth1", 1024)}, start + 2s, &rates) ==
            NetRateStatus::kReady && rates.size() == 2 &&
            rates[0].rates.rcv_kib_per_second == 1 &&
            rates[1].rates.rcv_kib_per_second == 1,
        "one coherent time baseline for all interfaces");
  Check(tracker.Update({Interface(2, "eth0", 3072),
                        Interface(2, "eth1", 2048)}, start + 3s, &rates) ==
            NetRateStatus::kError,
        "duplicate interface index rejected");
  Check(tracker.Update({Interface(2, "eth0", 4096),
                        Interface(3, "eth1", 3072)}, start + 4s, &rates) ==
            NetRateStatus::kReady && rates[0].rates.rcv_kib_per_second == 1,
        "failed input did not partially overwrite baselines");
}
void TestResolveSnapshotIdentity() {
  std::vector<monitor::NetRawSample> samples{
      Interface(2, "eth0", 0).sample,
      Interface(3, "eth1", 0).sample,
      Interface(1, "lo", 0).sample};
  std::vector<monitor::detail::NetInterfaceSample> output;
  auto resolver = [](const std::string& name) {
    if (name == "eth0") return 2u;
    if (name == "eth1") return 3u;
    return 0u;
  };
  Check(monitor::detail::ResolveNetDevInterfaces(samples, resolver, &output) &&
            output.size() == 2 && output[1].ifindex == 3,
        "fresh resolved identity uses non-loopback rows");
  Check(!monitor::detail::ResolveNetDevInterfaces(
            samples, [](const std::string&) { return 2u; }, &output),
        "ambiguous duplicate indexes rejected");
  samples[0].name = "renamed";
  Check(!monitor::detail::ResolveNetDevInterfaces(samples, resolver, &output)
            && output.size() == 2 && output[0].sample.name == "eth0",
        "unresolvable identity rejects whole snapshot without partial output");
}

void TestFixedTopologyLatchesChanges() {
  monitor::detail::FixedNetworkTopology topology;
  const std::vector<monitor::detail::NetInterfaceSample> original{
      Interface(2, "eth0", 1), Interface(3, "eth1", 2)};
  Check(topology.Reset(original), "initial topology");
  Check(topology.Observe({Interface(3, "eth1", 9),
                          Interface(2, "eth0", 8)}),
        "counter/row order changes are not topology changes");
  Check(!topology.Observe({Interface(2, "eth0", 2)}),
        "interface disappearance invalidates coverage");
  Check(!topology.Observe(original),
        "reappearance alone cannot prove original TC filter remains attached");
  Check(topology.Reset(original), "explicit restart restores known coverage");
  Check(!topology.Observe({Interface(2, "renamed", 1),
                           Interface(3, "eth1", 2)}),
        "ifindex-name identity change also invalidates coverage");
}
}  // namespace

int main() {
  TestSnapshotFieldsAndOrder();
  TestStrictNumericBounds();
  TestMalformedSnapshotIsTransactional();
  TestLastLineWithoutNewline();
  TestRateArithmetic();
  TestCheckedPerCpuAggregation();
  TestBaselinesFollowNetworkIdentity();
  TestWholeCycleRatePublication();
  TestResolveSnapshotIdentity();
  TestFixedTopologyLatchesChanges();
  std::cout << "network sampling contract cases passed\n";
}
