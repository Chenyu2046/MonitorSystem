#pragma once

// Shared userspace reader for the existing CPU-stat and SoftIRQ mmap ABI.
// Neither kernel writer publishes a sequence/version. Two equal bounded
// copies reduce observed in-flight updates, but cannot prove atomicity.

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <charconv>
#include <cstddef>
#include <cstring>
#include <optional>
#include <string>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

#include "monitor/monitor_inter.h"
#include "monitor/monitor_structs.h"

namespace monitor::cpu_mmap_detail {

constexpr std::size_t kMaxCpus = 256;
constexpr unsigned kSnapshotAttempts = 3;

// Both existing kernel modules have a fixed 256-entry ABI. Don't silently
// measure a truncated host or proceed if CPU capacity cannot be determined.
inline bool SupportedCpuCapacity(long configured_cpus) {
  return configured_cpus > 0 &&
         configured_cpus <= static_cast<long>(kMaxCpus);
}

template <std::size_t N>
std::optional<std::string> ParseCpuName(const char (&name)[N]) {
  const auto* end = static_cast<const char*>(std::memchr(name, '\0', N));
  if (!end || end - name < 4 || std::memcmp(name, "cpu", 3) != 0 ||
      (end - name > 4 && name[3] == '0')) {
    return std::nullopt;
  }
  // The kernel producer uses snprintf(..., "cpu%d", cpu); the numeric ID
  // need not be less than array capacity, as possible CPUs may be sparse.
  for (const char* cursor = name + 3; cursor != end; ++cursor) {
    if (*cursor < '0' || *cursor > '9') return std::nullopt;
  }
  int cpu_id = 0;
  const auto result = std::from_chars(name + 3, end, cpu_id);
  if (result.ec != std::errc{} || result.ptr != end) return std::nullopt;
  return std::string(name, end);
}

template <typename Record>
class ReadOnlyCpuMapping {
 public:
  explicit ReadOnlyCpuMapping(const char* path) {
    fd_ = open(path, O_RDONLY | O_CLOEXEC);
    if (fd_ >= 0) {
      address_ = mmap(nullptr, kBytes, PROT_READ, MAP_SHARED, fd_, 0);
    }
  }

  ~ReadOnlyCpuMapping() {
    if (address_ != MAP_FAILED) munmap(address_, kBytes);
    if (fd_ >= 0) close(fd_);
  }

  ReadOnlyCpuMapping(const ReadOnlyCpuMapping&) = delete;
  ReadOnlyCpuMapping& operator=(const ReadOnlyCpuMapping&) = delete;

  bool valid() const { return address_ != MAP_FAILED; }

  // The writer is outside the C++ process. Explicit volatile scalar reads
  // keep each copy independent and stop the compiler reusing a previous load.
  // The fields are naturally aligned in the existing ABI. This is still not
  // synchronization with the kernel writer; it only makes fresh observations.
  Record Read(std::size_t index) const {
    const auto* mapped = static_cast<const volatile Record*>(address_);
    const volatile Record& from = mapped[index];
    Record to{};
    for (std::size_t i = 0; i < sizeof(to.cpu_name); ++i) {
      to.cpu_name[i] = from.cpu_name[i];
    }
    if constexpr (std::is_same_v<Record, cpu_stat>) {
      to.user = from.user;
      to.nice = from.nice;
      to.system = from.system;
      to.idle = from.idle;
      to.iowait = from.iowait;
      to.irq = from.irq;
      to.softirq = from.softirq;
      to.steal = from.steal;
      to.guest = from.guest;
      to.guest_nice = from.guest_nice;
    } else {
      static_assert(std::is_same_v<Record, softirq_stat>);
      to.hi = from.hi;
      to.timer = from.timer;
      to.net_tx = from.net_tx;
      to.net_rx = from.net_rx;
      to.block = from.block;
      to.irq_poll = from.irq_poll;
      to.tasklet = from.tasklet;
      to.sched = from.sched;
      to.hrtimer = from.hrtimer;
      to.rcu = from.rcu;
    }
    return to;
  }

 private:
  static constexpr std::size_t kBytes = sizeof(Record) * kMaxCpus;
  int fd_ = -1;
  void* address_ = MAP_FAILED;
};

template <typename Record>
struct NamedCpuRecord {
  std::string name;
  Record raw;
};

// Copy only the existing prefix. The ABI specifies a sentinel, not that all
// after-sentinel bytes are cleared. A later stale record must not reappear.
template <typename Record, typename Read>
std::vector<Record> CopyCpuPrefix(Read& read) {
  std::vector<Record> result;
  result.reserve(kMaxCpus);
  for (std::size_t index = 0; index < kMaxCpus; ++index) {
    const Record record = read(index);
    if (record.cpu_name[0] == '\0') break;
    result.push_back(record);
  }
  return result;
}

template <typename Record>
bool SameCpuRecords(const std::vector<Record>& left,
                    const std::vector<Record>& right) {
  static_assert(std::has_unique_object_representations_v<Record>,
                "mmap record equality requires an ABI without padding");
  return left.size() == right.size() &&
         (left.empty() || std::memcmp(left.data(), right.data(),
                                      left.size() * sizeof(Record)) == 0);
}

template <typename Record>
bool DecodeCpuRecords(const std::vector<Record>& input,
                      std::vector<NamedCpuRecord<Record>>* output) {
  if (!output || input.empty() || input.size() > kMaxCpus) return false;
  std::vector<NamedCpuRecord<Record>> decoded;
  std::unordered_set<std::string> seen;
  decoded.reserve(input.size());
  seen.reserve(input.size());
  for (const auto& raw : input) {
    const auto name = ParseCpuName(raw.cpu_name);
    if (!name || !seen.insert(*name).second) return false;
    decoded.push_back({*name, raw});
  }
  *output = std::move(decoded);
  return true;
}

// Stable-copy check is bounded and writes the output only after successful
// structural validation. A changing image isn't a valid sample, and an invalid
// name/duplicate/empty image isn't a CPU topology. Equality is best effort
// only: without a writer-side sequence counter, a stable partial update can
// still pass this check, so no caller may claim an atomic kernel snapshot.
template <typename Record, typename Read>
CollectStatus ReadStableCpuSnapshot(Read read,
                                    std::vector<NamedCpuRecord<Record>>* output) {
  if (!output) return CollectStatus::kError;
  for (unsigned attempt = 0; attempt < kSnapshotAttempts; ++attempt) {
    const auto first = CopyCpuPrefix<Record>(read);
    const auto second = CopyCpuPrefix<Record>(read);
    if (!SameCpuRecords(first, second)) continue;
    return DecodeCpuRecords(second, output) ? CollectStatus::kOk
                                           : CollectStatus::kError;
  }
  return CollectStatus::kNotReady;
}

}  // namespace monitor::cpu_mmap_detail
