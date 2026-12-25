// Host-side deterministic tests of the ordinary network metric contracts.
#include <cstdlib>
#include <iostream>
#include <limits>
#include <sstream>

#include "monitor/detail/net_dev_snapshot.h"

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
}  // namespace

int main() {
  TestSnapshotFieldsAndOrder();
  TestStrictNumericBounds();
  TestMalformedSnapshotIsTransactional();
  TestLastLineWithoutNewline();
  std::cout << "network sampling contract cases passed\n";
}
