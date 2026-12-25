#include "monitor/net_monitor.h"

#include <chrono>
#include <fstream>
#include <utility>
#include <vector>

namespace monitor {

void AppendNetworkRates(const std::vector<detail::NetRateSample>& rates,
                        monitor::proto::MonitorInfo* monitor_info) {
  for (const auto& row : rates) {
    auto* net = monitor_info->add_net_info();
    net->set_name(row.sample.name);
    net->set_rcv_rate(row.rates.rcv_kib_per_second);
    net->set_send_rate(row.rates.snd_kib_per_second);
    net->set_rcv_packets_rate(row.rates.rcv_packets_per_second);
    net->set_send_packets_rate(row.rates.snd_packets_per_second);
    net->set_err_in(row.sample.err_in);
    net->set_err_out(row.sample.err_out);
    net->set_drop_in(row.sample.drop_in);
    net->set_drop_out(row.sample.drop_out);
    net->set_sample_valid(true);
  }
}

bool NetMonitor::Init() {
  rate_tracker_.Clear();
  std::ifstream file("/proc/net/dev");
  return file.good();
}

CollectStatus NetMonitor::UpdateOnce(
    monitor::proto::MonitorInfo* monitor_info) {
  if (!monitor_info) return CollectStatus::kError;
  const auto fail = [this] {
    // The identity of devices across an unreadable snapshot is unknown.
    rate_tracker_.Clear();
    return CollectStatus::kError;
  };
  std::ifstream file("/proc/net/dev");
  if (!file.is_open()) return fail();
  std::vector<NetRawSample> current;
  if (!ReadNetDevSnapshot(file, &current)) return fail();
  const auto now = std::chrono::steady_clock::now();
  std::vector<detail::NetInterfaceSample> interfaces;
  interfaces.reserve(current.size());
  for (auto& sample : current) {
    if (sample.name == "lo") continue;
    // Resolve fresh identity each cycle; never carry a baseline across a
    // known interface deletion/recreation or rename.
    const auto ifindex = if_nametoindex(sample.name.c_str());
    if (ifindex == 0) return fail();
    interfaces.push_back({ifindex, std::move(sample)});
  }
  std::vector<detail::NetRateSample> rates;
  const auto status = rate_tracker_.Update(interfaces, now, &rates);
  if (status == detail::NetRateStatus::kError) return fail();
  if (status == detail::NetRateStatus::kNotReady) return CollectStatus::kNotReady;
  AppendNetworkRates(rates, monitor_info);
  return CollectStatus::kOk;
}

}  // namespace monitor
