#include "monitor/cpu_softirq_monitor.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <chrono>
#include <cmath>
#include <limits>
#include <cstring>
#include <utility>
#include <vector>

#include "monitor/monitor_structs.h"

namespace monitor {

namespace cpu_softirq_detail {

bool ComputeRates(const Counters& current, const Counters& previous,
                  double seconds, Rates* rates) {
  if (!rates || !std::isfinite(seconds) || seconds <= 0.0) return false;
  Rates staged{};
  for (std::size_t i = 0; i < current.size(); ++i) {
    if (current[i] < previous[i]) return false;
    const double rate = static_cast<double>(current[i] - previous[i]) / seconds;
    // The protobuf fields use float, so even a finite double may not be
    // representable on the wire (e.g. a corrupted near-zero interval).
    if (!std::isfinite(rate) || rate > std::numeric_limits<float>::max()) {
      return false;
    }
    staged[i] = rate;
  }
  *rates = staged;  // never leave partial results on a late counter reset
  return true;
}

Counters FromRaw(const softirq_stat& raw) {
  return {raw.hi, raw.timer, raw.net_tx, raw.net_rx, raw.block, raw.irq_poll,
          raw.tasklet, raw.sched, raw.hrtimer, raw.rcu};
}

CollectStatus SoftIrqSampler::Observe(
    const std::vector<cpu_mmap_detail::NamedCpuRecord<softirq_stat>>& current,
    Clock::time_point now, monitor::proto::MonitorInfo* monitor_info) {
  if (!monitor_info) return CollectStatus::kError;
  if (current.empty() || current.size() > cpu_mmap_detail::kMaxCpus) {
    Reset();
    return CollectStatus::kError;
  }

  // Subtract after converting each epoch duration to long double; don't
  // overflow a signed duration representation on an extreme clock value.
  const auto seconds_at = [](Clock::time_point point) {
    return std::chrono::duration<long double>(point.time_since_epoch()).count();
  };
  const double seconds =
      static_cast<double>(seconds_at(now) - seconds_at(observed_at_));
  if (!baseline_.empty() && (!std::isfinite(seconds) || seconds <= 0.0)) {
    // A backward/nonadvancing clock makes both timestamps unusable as a rate
    // window; discard continuity rather than dividing by a fabricated interval.
    Reset();
    return CollectStatus::kNotReady;
  }

  decltype(baseline_) next;
  next.reserve(current.size());
  bool not_ready = baseline_.size() != current.size();
  struct Report {
    std::string name;
    Rates rates;
  };
  std::vector<Report> report;
  report.reserve(current.size());
  for (const auto& item : current) {
    const auto values = FromRaw(item.raw);
    if (!next.emplace(item.name, values).second) {
      Reset();
      return CollectStatus::kError;
    }
    const auto it = baseline_.find(item.name);
    if (it == baseline_.end()) {
      not_ready = true;
      continue;
    }
    Rates rates{};
    if (!ComputeRates(values, it->second, seconds, &rates)) not_ready = true;
    report.push_back({item.name, rates});
  }

  // Replace the set rather than retaining CPUs absent from the latest
  // observation. Topology changes and resets warm up a fresh baseline.
  baseline_ = std::move(next);
  observed_at_ = now;
  if (not_ready) return CollectStatus::kNotReady;

  for (const auto& item : report) {
    auto* message = monitor_info->add_soft_irq();
    message->set_cpu(item.name);
    message->set_hi(item.rates[0]);
    message->set_timer(item.rates[1]);
    message->set_net_tx(item.rates[2]);
    message->set_net_rx(item.rates[3]);
    message->set_block(item.rates[4]);
    message->set_irq_poll(item.rates[5]);
    message->set_tasklet(item.rates[6]);
    message->set_sched(item.rates[7]);
    message->set_hrtimer(item.rates[8]);
    message->set_rcu(item.rates[9]);
    message->set_sample_valid(true);
  }
  return CollectStatus::kOk;
}

}  // namespace cpu_softirq_detail

namespace {
constexpr const char* kDevicePath = "/dev/cpu_softirq_monitor";
}

bool CpuSoftIrqMonitor::Init() {
  sampler_.Reset();
  if (!cpu_mmap_detail::SupportedCpuCapacity(sysconf(_SC_NPROCESSORS_CONF))) {
    return false;
  }
  const cpu_mmap_detail::ReadOnlyCpuMapping<softirq_stat> mapping(kDevicePath);
  return mapping.valid();
}

CollectStatus CpuSoftIrqMonitor::UpdateOnce(
    monitor::proto::MonitorInfo* monitor_info) {
  if (!monitor_info) return CollectStatus::kError;
  if (!cpu_mmap_detail::SupportedCpuCapacity(sysconf(_SC_NPROCESSORS_CONF))) {
    sampler_.Reset();
    return CollectStatus::kError;
  }
  std::vector<cpu_mmap_detail::NamedCpuRecord<softirq_stat>> current;
  cpu_softirq_detail::SoftIrqSampler::Clock::time_point observed_at;
  {
    const cpu_mmap_detail::ReadOnlyCpuMapping<softirq_stat> mapping(kDevicePath);
    if (!mapping.valid()) {
      sampler_.Reset();
      return CollectStatus::kError;
    }
    const auto status = cpu_mmap_detail::ReadStableCpuSnapshot<softirq_stat>(
        [&mapping](std::size_t index) { return mapping.Read(index); }, &current);
    if (status != CollectStatus::kOk) {
      sampler_.Reset();
      return status;
    }
    observed_at = cpu_softirq_detail::SoftIrqSampler::Clock::now();
  }
  return sampler_.Observe(current, observed_at, monitor_info);
}

}  // namespace monitor
