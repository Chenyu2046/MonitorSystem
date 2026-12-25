#pragma once

/**
 * @file cpu_softirq_monitor.h
 * @brief Worker 逐核 SoftIRQ 累计计数和速率采集接口。
 *
 * 输入来自 cpu_softirq_monitor 内核模块通过 mmap 暴露的每核累计值；
 * 输出是 MonitorInfo.soft_irq。实现按两次采样的时间间隔计算每秒
 * 处理次数，NET_RX/NET_TX 可与网络包速率结合判断网络栈压力。
 */

#include <array>
#include <chrono>
#include <cstdint>
#include <string>
#include <unordered_map>

#include "monitor/monitor_inter.h"
#include "monitor/cpu_mmap_snapshot.h"
#include "monitor_info.pb.h"

namespace monitor {

namespace cpu_softirq_detail {

using Counters = std::array<std::uint64_t, 10>;
using Rates = std::array<double, 10>;

/** @brief 将两次累计计数转换为 events/s；reset、无效时间窗或无法用
 * protobuf float 表示的速率返回 false，且不改写输出。 */
bool ComputeRates(const Counters& current, const Counters& previous,
                  double seconds, Rates* rates);

// All per-CPU values in one accepted copy share the same userspace monotonic
// observation time. It is not the kernel producer's publication timestamp.
class SoftIrqSampler {
 public:
  using Clock = std::chrono::steady_clock;
  CollectStatus Observe(
      const std::vector<cpu_mmap_detail::NamedCpuRecord<softirq_stat>>& current,
      Clock::time_point now, monitor::proto::MonitorInfo* monitor_info);
  void Reset() { baseline_.clear(); }

 private:
  std::unordered_map<std::string, Counters> baseline_;
  Clock::time_point observed_at_{};
};

}  // namespace cpu_softirq_detail

/**
 * @brief 保存每个 CPU 核上一轮 SoftIRQ 计数和采样时间。
 *
 * 该结构是速率计算的缓存基线，不是本轮 protobuf 的最终值；时间点
 * 用 steady_clock 保证计算间隔不受系统墙上时钟调整影响。
 */
class CpuSoftIrqMonitor : public MonitorInter {

 public:
  CpuSoftIrqMonitor() {}
  /**
   * @brief 读取每核 SoftIRQ 累计计数并填充本轮速率。
   * @sideeffect 更新 sampler_；设备不可用时返回 kError。
   */
  bool Init() override;
  CollectStatus UpdateOnce(monitor::proto::MonitorInfo* monitor_info) override;
  void Stop() override { sampler_.Reset(); }

 private:
  cpu_softirq_detail::SoftIrqSampler sampler_;
};

}  // namespace monitor
