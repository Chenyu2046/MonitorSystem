#include "monitor/cpu_stat_monitor.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <limits>
#include <vector>
#include <utility>

#include "monitor/monitor_structs.h"

namespace monitor {

namespace cpu_stat_detail {

CpuStatDelta ComputeCpuStatDelta(const CpuStatSnapshot& current,
                                 const CpuStatSnapshot& previous) {
  CpuStatDelta delta;
  delta.counter_reset =
      current.user < previous.user || current.nice < previous.nice ||
      current.system < previous.system || current.idle < previous.idle ||
      current.io_wait < previous.io_wait || current.irq < previous.irq ||
      current.soft_irq < previous.soft_irq || current.steal < previous.steal ||
      current.guest < previous.guest || current.guest_nice < previous.guest_nice;
  if (delta.counter_reset) return delta;

  delta.user = current.user - previous.user;
  delta.nice = current.nice - previous.nice;
  delta.system = current.system - previous.system;
  delta.idle = current.idle - previous.idle;
  delta.io_wait = current.io_wait - previous.io_wait;
  delta.irq = current.irq - previous.irq;
  delta.soft_irq = current.soft_irq - previous.soft_irq;
  delta.steal = current.steal - previous.steal;
  std::uint64_t total = 0;
  for (const std::uint64_t value :
       {delta.user, delta.nice, delta.system, delta.idle,
        delta.io_wait, delta.irq, delta.soft_irq, delta.steal}) {
    if (value > std::numeric_limits<std::uint64_t>::max() - total) {
      delta.arithmetic_overflow = true;
      return delta;
    }
    total += value;
  }
  delta.total = total;
  // Both idle and IOWait were included in the checked total, so this
  // subtraction is safe and the reported busy percentage cannot exceed 100.
  delta.busy = total - delta.idle - delta.io_wait;
  return delta;
}

CpuStatSnapshot FromRaw(const cpu_stat& raw) {
  CpuStatSnapshot snapshot;
  snapshot.user = raw.user;
  snapshot.nice = raw.nice;
  snapshot.system = raw.system;
  snapshot.idle = raw.idle;
  snapshot.io_wait = raw.iowait;
  snapshot.irq = raw.irq;
  snapshot.soft_irq = raw.softirq;
  snapshot.steal = raw.steal;
  snapshot.guest = raw.guest;
  snapshot.guest_nice = raw.guest_nice;
  return snapshot;
}

CollectStatus CpuStatSampler::Observe(
    const std::vector<cpu_mmap_detail::NamedCpuRecord<cpu_stat>>& current,
    monitor::proto::MonitorInfo* monitor_info) {
  if (!monitor_info) return CollectStatus::kError;
  if (current.empty() || current.size() > cpu_mmap_detail::kMaxCpus) {
    Reset();
    return CollectStatus::kError;
  }

  // Every accepted sample refreshes the entire baseline set, not just keys
  // that happened to be present today. A removal/addition invalidates one
  // interval; returning CPU names cannot reuse stale pre-hotplug counters.
  decltype(baseline_) next;
  next.reserve(current.size());
  bool not_ready = baseline_.size() != current.size();
  struct Report {
    std::string name;
    CpuStatDelta delta;
  };
  std::vector<Report> report;
  report.reserve(current.size());

  for (const auto& item : current) {
    const auto snapshot = FromRaw(item.raw);
    if (!next.emplace(item.name, snapshot).second) {
      Reset();
      return CollectStatus::kError;
    }
    const auto it = baseline_.find(item.name);
    if (it == baseline_.end()) {
      not_ready = true;
      continue;
    }
    const auto delta = ComputeCpuStatDelta(snapshot, it->second);
    if (!delta.IsReportable()) not_ready = true;
    report.push_back({item.name, delta});
  }
  baseline_ = std::move(next);
  if (not_ready) return CollectStatus::kNotReady;

  // Do not publish partial protobuf samples if any CPU was unreportable.
  for (const auto& item : report) {
    const auto& delta = item.delta;
    auto* message = monitor_info->add_cpu_stat();
    const double total = static_cast<double>(delta.total);
    message->set_cpu_name(item.name);
    message->set_cpu_percent(delta.busy * 100.0 / total);
    message->set_usr_percent(delta.user * 100.0 / total);
    message->set_system_percent(delta.system * 100.0 / total);
    message->set_nice_percent(delta.nice * 100.0 / total);
    message->set_idle_percent(delta.idle * 100.0 / total);
    message->set_io_wait_percent(delta.io_wait * 100.0 / total);
    message->set_irq_percent(delta.irq * 100.0 / total);
    message->set_soft_irq_percent(delta.soft_irq * 100.0 / total);
    message->set_sample_valid(true);
  }
  return CollectStatus::kOk;
}

}  // namespace cpu_stat_detail

namespace {
constexpr const char* kCpuStatDevice = "/dev/cpu_stat_monitor";
}

bool CpuStatMonitor::Init() {
  sampler_.Reset();
  if (!cpu_mmap_detail::SupportedCpuCapacity(sysconf(_SC_NPROCESSORS_CONF))) {
    return false;
  }
  const cpu_mmap_detail::ReadOnlyCpuMapping<cpu_stat> mapping(kCpuStatDevice);
  return mapping.valid();
}

CollectStatus CpuStatMonitor::UpdateOnce(
    monitor::proto::MonitorInfo* monitor_info) {
  if (!monitor_info) return CollectStatus::kError;
  if (!cpu_mmap_detail::SupportedCpuCapacity(sysconf(_SC_NPROCESSORS_CONF))) {
    sampler_.Reset();
    return CollectStatus::kError;
  }
  std::vector<cpu_mmap_detail::NamedCpuRecord<cpu_stat>> current;
  {
    const cpu_mmap_detail::ReadOnlyCpuMapping<cpu_stat> mapping(kCpuStatDevice);
    if (!mapping.valid()) {
      sampler_.Reset();
      return CollectStatus::kError;
    }
    const auto status = cpu_mmap_detail::ReadStableCpuSnapshot<cpu_stat>(
        [&mapping](std::size_t index) { return mapping.Read(index); }, &current);
    if (status != CollectStatus::kOk) {
      // No trustworthy continuity through a failed/moving device image.
      sampler_.Reset();
      return status;
    }
  }
  return sampler_.Observe(current, monitor_info);
}

}  // namespace monitor
