/**
 * @file cpu_stat_monitor_test.cpp
 * @brief 验证 CPU 累计计数器整数 delta、reset 和恢复语义。
 */

#include <cassert>
#include <cstdint>
#include <array>
#include <cstring>
#include <string>
#include <limits>
#include <filesystem>
#include <iterator>

#include "monitor/cpu_stat_monitor.h"
#include "monitor/cpu_mmap_snapshot.h"

namespace {

using monitor::cpu_stat_detail::ComputeCpuStatDelta;
using monitor::cpu_stat_detail::CpuStatSnapshot;

/**
 * @brief 验证巨大累计值下的小增量仍能精确计算。
 * 回归风险：累计 uint64_t 若重新先转 float 再相减，会丢失短窗口增量。
 */
void TestLargeCountersKeepSmallDeltasExact() {
  CpuStatSnapshot previous;
  previous.user = 10'000'000'000ULL;
  previous.idle = 10'000'000'000ULL;

  CpuStatSnapshot current = previous;
  current.user += 10;
  current.idle += 90;

  const auto delta = ComputeCpuStatDelta(current, previous);
  assert(!delta.counter_reset);
  assert(delta.IsReportable());
  assert(delta.user == 10);
  assert(delta.idle == 90);
  assert(delta.total == 100);
  assert(delta.busy == 10);
  assert(static_cast<double>(delta.busy) / delta.total * 100.0 == 10.0);
}

/** @brief 验证零增量不生成可上报样本。 */
void TestZeroDeltaIsNotReportable() {
  CpuStatSnapshot snapshot;
  const auto delta = ComputeCpuStatDelta(snapshot, snapshot);
  assert(!delta.counter_reset);
  assert(delta.total == 0);
  assert(!delta.IsReportable());
}

/** @brief 验证 reset 不发生 uint64_t 下溢，并可从新基线恢复。 */
void TestCounterResetDoesNotUnderflow() {
  CpuStatSnapshot previous;
  previous.user = 1000;
  previous.idle = 1000;

  CpuStatSnapshot reset = previous;
  reset.user = 100;
  reset.idle = 100;
  const auto reset_delta = ComputeCpuStatDelta(reset, previous);
  assert(reset_delta.counter_reset);
  assert(reset_delta.total == 0);
  assert(!reset_delta.IsReportable());

  CpuStatSnapshot recovered = reset;
  recovered.user += 10;
  recovered.idle += 90;
  const auto recovered_delta = ComputeCpuStatDelta(recovered, reset);
  assert(!recovered_delta.counter_reset);
  assert(recovered_delta.IsReportable());
  assert(recovered_delta.total == 100);
}

void TestCpuDeltaRejectsAggregateOverflow() {
  CpuStatSnapshot previous;
  CpuStatSnapshot current;
  current.user = std::numeric_limits<std::uint64_t>::max();
  current.system = 1;
  const auto overflow = ComputeCpuStatDelta(current, previous);
  assert(!overflow.counter_reset);
  assert(overflow.arithmetic_overflow);
  assert(!overflow.IsReportable());
  assert(overflow.total == 0);

  current.user = std::numeric_limits<std::uint64_t>::max() - 1;
  const auto boundary = ComputeCpuStatDelta(current, previous);
  assert(!boundary.arithmetic_overflow);
  assert(boundary.IsReportable());
  assert(boundary.total == std::numeric_limits<std::uint64_t>::max());
  assert(boundary.busy == boundary.total);
}

void TestCpuBusyExcludesWaitAndIncludesSteal() {
  CpuStatSnapshot previous;
  CpuStatSnapshot current;
  current.user = 10;
  current.nice = 5;
  current.system = 5;
  current.idle = 50;
  current.io_wait = 20;
  current.irq = 2;
  current.soft_irq = 3;
  current.steal = 5;
  current.guest = 100;
  current.guest_nice = 100;
  const auto delta = ComputeCpuStatDelta(current, previous);
  assert(delta.IsReportable());
  assert(delta.total == 100 && delta.busy == 30);
}

cpu_stat RawCpu(const char* name, std::uint64_t value = 1) {
  cpu_stat raw{};
  std::strncpy(raw.cpu_name, name, sizeof(raw.cpu_name) - 1);
  raw.user = value;
  return raw;
}

void TestCpuNameBoundsAndCapacity() {
  using namespace monitor::cpu_mmap_detail;
  assert(SupportedCpuCapacity(1));
  assert(SupportedCpuCapacity(256));
  assert(!SupportedCpuCapacity(0));
  assert(!SupportedCpuCapacity(-1));
  assert(!SupportedCpuCapacity(257));
  assert(ParseCpuName(RawCpu("cpu0").cpu_name) == std::string("cpu0"));
  assert(ParseCpuName(RawCpu("cpu1024").cpu_name) == std::string("cpu1024"));
  for (const auto* bad : {"", "cpu", "cpu-1", "cpu+1", "cpu01", "cpu1x",
                           "cpu 2", "cpu2147483648", "CPU0", "all"}) {
    assert(!ParseCpuName(RawCpu(bad).cpu_name));
  }
  cpu_stat unterminated{};
  std::memset(unterminated.cpu_name, 'a', sizeof(unterminated.cpu_name));
  assert(!ParseCpuName(unterminated.cpu_name));
}

void TestCpuSnapshotValidationAndBoundedRetry() {
  using namespace monitor::cpu_mmap_detail;
  std::vector<NamedCpuRecord<cpu_stat>> output;
  std::array<cpu_stat, 4> image{
      RawCpu("cpu0", 10), RawCpu("cpu1024", 20), {}, RawCpu("cpu9", 999)};
  const auto read = [&image](std::size_t index) {
    assert(index < image.size());
    return image[index];
  };
  assert(ReadStableCpuSnapshot<cpu_stat>(read, &output) == monitor::CollectStatus::kOk);
  assert(output.size() == 2);
  assert(output[1].name == "cpu1024");  // stale bytes after sentinel ignored
  image[1] = RawCpu("cpu0");
  assert(ReadStableCpuSnapshot<cpu_stat>(read, &output) == monitor::CollectStatus::kError);
  assert(output.size() == 2 && output[1].name == "cpu1024");
  image[1] = RawCpu("bad");
  assert(ReadStableCpuSnapshot<cpu_stat>(read, &output) == monitor::CollectStatus::kError);
  std::memset(image[1].cpu_name, 'x', sizeof(image[1].cpu_name));
  assert(ReadStableCpuSnapshot<cpu_stat>(read, &output) == monitor::CollectStatus::kError);
  image[0] = {};
  assert(ReadStableCpuSnapshot<cpu_stat>(read, &output) == monitor::CollectStatus::kError);

  unsigned copies = 0;
  const auto changing = [&copies](std::size_t index) {
    if (index != 0) return cpu_stat{};
    return RawCpu("cpu0", ++copies);
  };
  assert(ReadStableCpuSnapshot<cpu_stat>(changing, &output) ==
         monitor::CollectStatus::kNotReady);
  assert(copies == 2 * kSnapshotAttempts);
  assert(output[1].name == "cpu1024");

  copies = 0;
  const auto settles = [&copies](std::size_t index) {
    if (index != 0) return cpu_stat{};
    const auto value = ++copies == 1 ? 10 : 20;
    return RawCpu("cpu0", value);
  };
  assert(ReadStableCpuSnapshot<cpu_stat>(settles, &output) ==
         monitor::CollectStatus::kOk);
  assert(copies == 4);
  assert(output.size() == 1 && output[0].raw.user == 20);
}

void TestFullMmapPrefixAtCapacity() {
  using namespace monitor::cpu_mmap_detail;
  std::vector<NamedCpuRecord<cpu_stat>> output;
  std::size_t reads = 0;
  const auto full = [&reads](std::size_t index) {
    assert(index < kMaxCpus);
    ++reads;
    return RawCpu(("cpu" + std::to_string(index + 100)).c_str());
  };
  assert(ReadStableCpuSnapshot<cpu_stat>(full, &output) ==
         monitor::CollectStatus::kOk);
  assert(reads == 2 * kMaxCpus);
  assert(output.size() == kMaxCpus);
  assert(output.back().name == "cpu355");
}

std::size_t CountOpenDescriptors() {
  return static_cast<std::size_t>(std::distance(
      std::filesystem::directory_iterator("/proc/self/fd"),
      std::filesystem::directory_iterator()));
}

void TestCpuMappingOwnsFileDescriptorOnSuccessAndFailure() {
  using namespace monitor::cpu_mmap_detail;
  // A private fixture file exercises the real mmap/volatile-read/munmap path;
  // it is not live kernel module evidence.
  char path[] = "/tmp/kernscope-cpu-mmap-test-XXXXXX";
  const int fd = mkstemp(path);
  assert(fd >= 0);
  assert(ftruncate(fd, sizeof(cpu_stat) * kMaxCpus) == 0);
  auto expected = RawCpu("cpu12", 10);
  expected.guest_nice = 123;
  assert(pwrite(fd, &expected, sizeof(expected), 0) ==
         static_cast<ssize_t>(sizeof(expected)));
  assert(close(fd) == 0);

  const auto before = CountOpenDescriptors();
  {
    ReadOnlyCpuMapping<cpu_stat> mapping(path);
    assert(mapping.valid());
    std::vector<NamedCpuRecord<cpu_stat>> records;
    assert(ReadStableCpuSnapshot<cpu_stat>(
               [&mapping](std::size_t index) { return mapping.Read(index); },
               &records) == monitor::CollectStatus::kOk);
    assert(records.size() == 1 && records[0].name == "cpu12");
    assert(records[0].raw.user == 10 && records[0].raw.guest_nice == 123);
  }
  assert(unlink(path) == 0);
  assert(CountOpenDescriptors() == before);

  // /dev/null opens successfully but cannot be mmap'd: the failed mapping
  // must still close its descriptor. The now-removed fixture exercises open
  // failure without assuming any other path on the test host.
  for (int attempt = 0; attempt < 25; ++attempt) {
    const ReadOnlyCpuMapping<cpu_stat> failed_mmap("/dev/null");
    assert(!failed_mmap.valid());
    const ReadOnlyCpuMapping<cpu_stat> failed_open(path);
    assert(!failed_open.valid());
  }
  assert(CountOpenDescriptors() == before);
}

void TestCpuSamplerTopologyAndResetRecovery() {
  using monitor::CollectStatus;
  using monitor::cpu_mmap_detail::NamedCpuRecord;
  monitor::cpu_stat_detail::CpuStatSampler sampler;
  const auto sample = [](const char* name, std::uint64_t user,
                         std::uint64_t idle) {
    auto raw = RawCpu(name, user);
    raw.idle = idle;
    return NamedCpuRecord<cpu_stat>{name, raw};
  };
  monitor::proto::MonitorInfo message;
  assert(sampler.Observe({sample("cpu0", 100, 900), sample("cpu1", 200, 800)},
                         &message) == CollectStatus::kNotReady);
  assert(message.cpu_stat_size() == 0);

  // Reordered records still use the per-name baseline.
  assert(sampler.Observe({sample("cpu1", 220, 880), sample("cpu0", 110, 990)},
                         &message) == CollectStatus::kOk);
  assert(message.cpu_stat_size() == 2);
  assert(message.cpu_stat(0).cpu_name() == "cpu1");
  assert(message.cpu_stat(0).cpu_percent() == 20.0f);
  assert(message.cpu_stat(1).cpu_percent() == 10.0f);
  message.Clear();

  assert(sampler.Observe({sample("cpu0", 120, 1080)}, &message) ==
         CollectStatus::kNotReady);  // cpu1 removed
  assert(message.cpu_stat_size() == 0);
  assert(sampler.Observe({sample("cpu0", 130, 1170)}, &message) ==
         CollectStatus::kOk);
  assert(message.cpu_stat_size() == 1);
  message.Clear();

  assert(sampler.Observe({sample("cpu0", 140, 1260), sample("cpu1", 300, 900)},
                         &message) == CollectStatus::kNotReady);
  assert(message.cpu_stat_size() == 0);  // cpu1 must warm up again
  assert(sampler.Observe({sample("cpu0", 150, 1350), sample("cpu1", 320, 980)},
                         &message) == CollectStatus::kOk);
  assert(message.cpu_stat_size() == 2);
  assert(message.cpu_stat(1).cpu_percent() == 20.0f);
  message.Clear();

  // Reset or zero-delta of one CPU must not publish the other CPU alone.
  assert(sampler.Observe({sample("cpu0", 10, 90), sample("cpu1", 340, 1060)},
                         &message) == CollectStatus::kNotReady);
  assert(message.cpu_stat_size() == 0);
  assert(sampler.Observe({sample("cpu0", 20, 180), sample("cpu1", 360, 1140)},
                         &message) == CollectStatus::kOk);
  message.Clear();
  assert(sampler.Observe({sample("cpu0", 20, 180), sample("cpu1", 380, 1220)},
                         &message) == CollectStatus::kNotReady);
  assert(message.cpu_stat_size() == 0);
  sampler.Reset();
  assert(sampler.Observe({sample("cpu0", 30, 270), sample("cpu1", 400, 1300)},
                         &message) == CollectStatus::kNotReady);
  assert(message.cpu_stat_size() == 0);
}

}  // namespace

int main() {
  TestLargeCountersKeepSmallDeltasExact();
  TestZeroDeltaIsNotReportable();
  TestCounterResetDoesNotUnderflow();
  TestCpuDeltaRejectsAggregateOverflow();
  TestCpuBusyExcludesWaitAndIncludesSteal();
  TestCpuNameBoundsAndCapacity();
  TestCpuSnapshotValidationAndBoundedRetry();
  TestFullMmapPrefixAtCapacity();
  TestCpuSamplerTopologyAndResetRecovery();
  TestCpuMappingOwnsFileDescriptorOnSuccessAndFailure();
  return 0;
}
