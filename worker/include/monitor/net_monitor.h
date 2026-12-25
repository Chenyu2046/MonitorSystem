#pragma once

/**
 * @file net_monitor.h
 * @brief Worker /proc/net/dev 网络指标接口。
 *
 * NetMonitor 属于普通网络监控路径，读取接口累计字节/包/错误/丢弃并
 * 计算速率；ENABLE_EBPF 打开时 MetricCollector 选择 NetEbpfMonitor，
 * 但其输出仍填充相同的 MonitorInfo.net_info 语义。
 */

#include <chrono>
#include <cstdint>
#include <string>
#include <unordered_map>

#include "monitor/monitor_inter.h"
#include "monitor/detail/network_rate_tracker.h"
#include "monitor_info.pb.h"

namespace monitor {
/**
 * @brief 维护网卡上一轮网络累计计数，用于计算接口速率。
 */
// Both ordinary network sources publish the same units/packet-rate fields.
void AppendNetworkRates(const std::vector<detail::NetRateSample>& rates,
                        monitor::proto::MonitorInfo* monitor_info);

class NetMonitor : public MonitorInter {
 public:
  NetMonitor() = default;
  bool Init() override;
  /**
   * @brief 读取 /proc/net/dev 并填充每个接口的包/字节速率及错误计数。
   * @sideeffect 首次、新网卡或重置后的累计值只建立基线，不伪造零速率。
   */
  CollectStatus UpdateOnce(monitor::proto::MonitorInfo* monitor_info) override;
  void Stop() override { rate_tracker_.Clear(); }

 private:
  detail::NetworkRateTracker rate_tracker_;
};

}  // namespace monitor
