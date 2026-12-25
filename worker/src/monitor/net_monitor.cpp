#include "monitor/net_monitor.h"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <utility>
#include <vector>

namespace monitor {

bool NetMonitor::Init() {
  std::ifstream file("/proc/net/dev");
  return file.good();
}

CollectStatus NetMonitor::UpdateOnce(
    monitor::proto::MonitorInfo* monitor_info) {
  if (!monitor_info) return CollectStatus::kError;
  std::ifstream file("/proc/net/dev");
  if (!file.is_open()) return CollectStatus::kError;
  std::vector<NetRawSample> current;
  if (!ReadNetDevSnapshot(file, &current)) return CollectStatus::kError;
  current.erase(std::remove_if(current.begin(), current.end(),
                              [](const auto& sample) {
                                return sample.name == "lo";
                              }),
                current.end());
  if (current.empty()) return CollectStatus::kError;
  const auto now = std::chrono::steady_clock::now();

  bool not_ready = false;
  struct Report {
    NetRawSample current;
    NetInfo previous;
  };
  std::vector<Report> report;
  report.reserve(current.size());
  for (const auto& sample : current) {
    auto it = last_net_info_.find(sample.name);
    if (it == last_net_info_.end()) {
      not_ready = true;
      continue;
    }
    const auto& previous = it->second.sample;
    if (sample.rcv_bytes < previous.rcv_bytes ||
        sample.rcv_packets < previous.rcv_packets ||
        sample.snd_bytes < previous.snd_bytes ||
        sample.snd_packets < previous.snd_packets) {
      not_ready = true;
    }
    if (std::chrono::duration<double>(now - it->second.timepoint).count() <=
        0) {
      not_ready = true;
    }
    report.push_back({sample, it->second});
  }
  for (const auto& sample : current) {
    last_net_info_[sample.name] = {sample, now};
  }
  if (not_ready) return CollectStatus::kNotReady;

  for (const auto& item : report) {
    const double dt = std::chrono::duration<double>(
                          now - item.previous.timepoint)
                          .count();
    const auto& current_sample = item.current;
    const auto& previous = item.previous.sample;
    auto* net = monitor_info->add_net_info();
    net->set_name(current_sample.name);
    net->set_rcv_rate((current_sample.rcv_bytes - previous.rcv_bytes) /
                      1024.0 / dt);
    net->set_rcv_packets_rate(
        (current_sample.rcv_packets - previous.rcv_packets) / dt);
    net->set_send_rate((current_sample.snd_bytes - previous.snd_bytes) /
                       1024.0 / dt);
    net->set_send_packets_rate(
        (current_sample.snd_packets - previous.snd_packets) / dt);
    net->set_err_in(current_sample.err_in);
    net->set_err_out(current_sample.err_out);
    net->set_drop_in(current_sample.drop_in);
    net->set_drop_out(current_sample.drop_out);
    net->set_sample_valid(true);
  }
  return CollectStatus::kOk;
}

}  // namespace monitor
