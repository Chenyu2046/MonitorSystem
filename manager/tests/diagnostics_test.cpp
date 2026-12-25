/**
 * @file diagnostics_test.cpp
 * @brief 验证 Evidence/RootCause/Incident、Probe 降级和持久化状态语义。
 *
 * 测试输入来自构造的 MonitorInfo/DiagnosticSnapshot，防止把平均 CPU、
 * profiling 样本、lock wait 和 MySQL 降级状态解释错误。
 */

#include <algorithm>
#include <cassert>
#include <array>
#include <chrono>
#include <cmath>
#include <limits>
#include <string>

#include "diagnostics/evidence_builder.h"
#include "diagnostics/evidence_type_codec.h"
#include "diagnostics/incident_store.h"
#include "diagnostics/root_cause_engine.h"
#include "host_manager.h"
#include "mysql_timeout_config.h"

namespace {

/** @brief 构造带 CPU、load 和 OnCPU stack 的诊断输入。 */
monitor::proto::MonitorInfo MakeCpuProfileInfo() {
  monitor::proto::MonitorInfo info;
  auto* cpu = info.add_cpu_stat();
  cpu->set_cpu_percent(92.0);
  cpu->set_io_wait_percent(2.0);
  cpu->set_sample_valid(true);
  info.mutable_cpu_load()->set_load_avg_1(8.0);
  info.mutable_cpu_load()->set_sample_valid(true);
  auto* diagnostic = info.mutable_diagnostic();
  diagnostic->set_state(monitor::proto::OBSERVABILITY_PROFILING);
  auto* profile = diagnostic->add_oncpu_profiles();
  profile->set_pid(100);
  profile->set_tid(101);
  profile->set_samples(200);
  auto* user_frame = profile->add_user_stack();
  user_frame->set_address(0x1234);
  user_frame->set_symbol("busy_loop+0x4");
  auto* kernel_frame = profile->add_kernel_stack();
  kernel_frame->set_address(0x5678);
  kernel_frame->set_symbol("finish_task_switch+0x8");
  return info;
}

/** @brief 验证 CPU evidence 取 peak core 而不是平均值。 */
void TestCpuEvidenceUsesPeakCore() {
  monitor::proto::MonitorInfo info;
  info.add_cpu_stat()->set_cpu_percent(20.0);
  info.add_cpu_stat()->set_cpu_percent(95.0);

  monitor::diagnostics::EvidenceBuilder builder;
  const auto evidence = builder.Build(info, std::chrono::system_clock::now());
  for (const auto& item : evidence) {
    if (item.type == monitor::diagnostics::EvidenceType::kCpuUsage) {
      assert(item.value == 95.0);
      return;
    }
  }
  assert(false);
}

/** @brief 验证 CPU 根因需要多条组合证据。 */
void TestCpuRuleRequiresMultipleSignals() {
  monitor::diagnostics::EvidenceBuilder builder;
  monitor::diagnostics::RootCauseEngine engine;
  const auto timestamp = std::chrono::system_clock::now();

  const auto evidence = builder.Build(MakeCpuProfileInfo(), timestamp);
  const auto causes = engine.Evaluate(evidence);
  assert(!causes.empty());
  assert(causes.front().type ==
         monitor::diagnostics::RootCauseType::kCpuSaturation);
  assert(causes.front().confidence >= 0.75);
  bool saw_stack_detail = false;
  for (const auto& item : evidence) {
    if (item.type == monitor::diagnostics::EvidenceType::kOnCpuStack) {
      saw_stack_detail = item.detail.find("busy_loop+0x4") != std::string::npos &&
                         item.detail.find("finish_task_switch+0x8") !=
                             std::string::npos;
    }
  }
  assert(saw_stack_detail);

  monitor::proto::MonitorInfo cpu_only;
  auto* cpu = cpu_only.add_cpu_stat();
  cpu->set_cpu_percent(95.0);
  const auto insufficient = builder.Build(cpu_only, timestamp);
  assert(engine.Evaluate(insufficient).empty());
}

/** @brief 验证磁盘组合根因和 incident active/close/history。 */
void TestDiskRuleAndIncidentStore() {
  monitor::proto::MonitorInfo info;
  auto* cpu = info.add_cpu_stat();
  cpu->set_io_wait_percent(30.0);
  auto* disk = info.add_disk_info();
  disk->set_util_percent(98.0);
  disk->set_avg_read_latency_ms(50.0);
  auto* diagnostic = info.mutable_diagnostic();
  diagnostic->set_state(monitor::proto::OBSERVABILITY_DIAGNOSTIC);
  auto* profile = diagnostic->add_offcpu_profiles();
  profile->set_pid(200);
  profile->set_total_offcpu_ns(1000000000);
  auto* block_signal = diagnostic->add_signals();
  block_signal->set_metric("block_io_avg_latency_ms");
  block_signal->set_value(50.0);
  block_signal->set_unit("ms");
  block_signal->set_target("host");

  const auto timestamp = std::chrono::system_clock::now();
  monitor::diagnostics::EvidenceBuilder builder;
  monitor::diagnostics::RootCauseEngine engine;
  const auto evidence = builder.Build(info, timestamp);
  const auto causes = engine.Evaluate(evidence);
  assert(!causes.empty());
  assert(causes.front().type ==
         monitor::diagnostics::RootCauseType::kDiskIoSaturation);
  bool saw_bpf_block_latency = false;
  for (const auto& item : evidence) {
    saw_bpf_block_latency =
        saw_bpf_block_latency ||
        item.type == monitor::diagnostics::EvidenceType::kBpfBlockLatency;
  }
  assert(saw_bpf_block_latency);

  monitor::diagnostics::IncidentStore store;
  store.Observe("host-a", "DIAGNOSTIC", evidence, causes, timestamp);
  const auto active = store.Active("host-a");
  assert(active.size() == 1);
  assert(active.front().active);
  assert(store.Get(active.front().id).has_value());
  store.Observe("host-a", "COOLDOWN", evidence, {},
                timestamp + std::chrono::seconds(1));
  const auto history = store.List("host-a");
  assert(history.size() == 1);
  assert(!history.front().active);
}

/** @brief 验证网络栈压力需要包速率、SoftIRQ、重传等多证据。 */
void TestNetworkEvidenceRequiresAllSignals() {
  monitor::proto::MonitorInfo info;
  auto* net = info.add_net_info();
  net->set_rcv_packets_rate(120000.0);
  net->set_sample_valid(true);
  auto* softirq = info.add_soft_irq();
  softirq->set_net_rx(120000);
  softirq->set_sample_valid(true);
  auto* diagnostic = info.mutable_diagnostic();
  auto* retrans = diagnostic->add_signals();
  retrans->set_metric("tcp_retransmissions");
  retrans->set_value(3.0);
  retrans->set_unit("count");
  retrans->set_target("pid:7/tgid:7");

  monitor::diagnostics::EvidenceBuilder builder;
  monitor::diagnostics::RootCauseEngine engine;
  const auto timestamp = std::chrono::system_clock::now();
  const auto evidence = builder.Build(info, timestamp);
  const auto causes = engine.Evaluate(evidence);
  assert(!causes.empty());
  assert(causes.front().type ==
         monitor::diagnostics::RootCauseType::kNetworkStackPressure);
  bool saw_target = false;
  for (const auto& item : evidence) {
    if (item.type == monitor::diagnostics::EvidenceType::kTcpRetrans) {
      saw_target = item.target == "pid:7/tgid:7";
    }
  }
  assert(saw_target);

  monitor::proto::MonitorInfo single_signal;
  auto* single_diagnostic = single_signal.mutable_diagnostic();
  auto* single_retrans = single_diagnostic->add_signals();
  single_retrans->set_metric("tcp_retransmissions");
  single_retrans->set_value(3.0);
  const auto insufficient = builder.Build(single_signal, timestamp);
  assert(engine.Evaluate(insufficient).empty());
}

void TestEvidenceUsesPerCpuLoadAndSoftIrq() {
  monitor::proto::MonitorInfo info;
  for (int index = 0; index < 8; ++index) {
    auto* cpu = info.add_cpu_stat();
    cpu->set_cpu_percent(20.0);
    cpu->set_sample_valid(true);
  }
  info.mutable_cpu_load()->set_load_avg_1(4.0);
  info.mutable_cpu_load()->set_sample_valid(true);

  auto* first = info.add_soft_irq();
  first->set_net_rx(30000);
  first->set_net_tx(10000);
  first->set_sample_valid(true);
  auto* second = info.add_soft_irq();
  second->set_net_rx(10000);
  second->set_net_tx(60000);
  second->set_sample_valid(true);

  monitor::diagnostics::EvidenceBuilder builder;
  const auto evidence = builder.Build(
      info, std::chrono::system_clock::time_point{});
  bool saw_load = false;
  bool saw_softirq = false;
  for (const auto& item : evidence) {
    if (item.type == monitor::diagnostics::EvidenceType::kRunQueue) {
      assert(item.value == 0.5);
      saw_load = true;
    }
    if (item.type == monitor::diagnostics::EvidenceType::kSoftirqNetRx) {
      assert(item.value == 70000.0);
      saw_softirq = true;
    }
  }
  assert(saw_load && saw_softirq);
}

bool HasEvidence(const std::vector<monitor::diagnostics::Evidence>& evidence,
                 monitor::diagnostics::EvidenceType type) {
  for (const auto& item : evidence) {
    if (item.type == type) return true;
  }
  return false;
}

bool HasCause(const std::vector<monitor::diagnostics::RootCause>& causes,
             monitor::diagnostics::RootCauseType type) {
  for (const auto& cause : causes) {
    if (cause.type == type) return true;
  }
  return false;
}

/** @brief 验证无 stack frame 的 profiling 样本不虚构 stack evidence。 */
void TestEmptyProfilesDoNotBecomeStackEvidence() {
  monitor::proto::MonitorInfo info;
  auto* cpu = info.add_cpu_stat();
  cpu->set_cpu_percent(20.0);
  auto* diagnostic = info.mutable_diagnostic();
  auto* on_cpu = diagnostic->add_oncpu_profiles();
  on_cpu->set_samples(10);
  auto* off_cpu = diagnostic->add_offcpu_profiles();
  off_cpu->set_total_offcpu_ns(2000000000);

  monitor::diagnostics::EvidenceBuilder builder;
  monitor::diagnostics::RootCauseEngine engine;
  const auto evidence =
      builder.Build(info, std::chrono::system_clock::now());
  assert(!HasEvidence(evidence,
                      monitor::diagnostics::EvidenceType::kOnCpuStack));
  assert(!HasEvidence(evidence,
                      monitor::diagnostics::EvidenceType::kOffCpuStack));
  assert(!HasEvidence(evidence,
                      monitor::diagnostics::EvidenceType::kLockWaitStack));
  assert(!HasCause(engine.Evaluate(evidence),
                   monitor::diagnostics::RootCauseType::kLockContention));
}

/** @brief 验证锁竞争规则必须命中 lock-wait stack。 */
void TestLockContentionRequiresLockWaitStack() {
  monitor::proto::MonitorInfo info;
  auto* cpu = info.add_cpu_stat();
  cpu->set_cpu_percent(20.0);
  auto* profile = info.mutable_diagnostic()->add_offcpu_profiles();
  profile->set_pid(300);
  profile->set_samples(10);
  profile->set_total_offcpu_ns(2000000000);
  profile->add_kernel_stack()->set_symbol("futex_wait");
  profile->add_kernel_stack()->set_symbol("pthread_mutex_lock");

  monitor::diagnostics::EvidenceBuilder builder;
  monitor::diagnostics::RootCauseEngine engine;
  const auto evidence =
      builder.Build(info, std::chrono::system_clock::now());
  assert(HasEvidence(evidence,
                     monitor::diagnostics::EvidenceType::kOffCpuStack));
  assert(HasEvidence(evidence,
                     monitor::diagnostics::EvidenceType::kLockWaitStack));
  assert(HasCause(engine.Evaluate(evidence),
                  monitor::diagnostics::RootCauseType::kLockContention));
}

/** @brief 验证普通磁盘等待不会误判为锁竞争。 */
void TestDiskWaitDoesNotBecomeLockContention() {
  monitor::proto::MonitorInfo info;
  auto* cpu = info.add_cpu_stat();
  cpu->set_cpu_percent(20.0);
  cpu->set_io_wait_percent(30.0);
  auto* disk = info.add_disk_info();
  disk->set_util_percent(98.0);
  disk->set_avg_read_latency_ms(50.0);
  auto* profile = info.mutable_diagnostic()->add_offcpu_profiles();
  profile->set_samples(10);
  profile->set_total_offcpu_ns(2000000000);
  profile->add_kernel_stack()->set_symbol("io_schedule");

  monitor::diagnostics::EvidenceBuilder builder;
  monitor::diagnostics::RootCauseEngine engine;
  const auto causes =
      engine.Evaluate(builder.Build(info, std::chrono::system_clock::now()));
  assert(HasCause(causes,
                  monitor::diagnostics::RootCauseType::kDiskIoSaturation));
  assert(!HasCause(causes,
                   monitor::diagnostics::RootCauseType::kLockContention));
}

/** @brief 验证 requested 但 unavailable/未 attach 的 Probe 产生降级证据。 */
void TestProbeCapabilityDegradedEvidence() {
  monitor::proto::MonitorInfo info;
  auto* status = info.mutable_diagnostic()->add_probe_status();
  status->set_probe("BLOCK_IO");
  status->set_requested(true);
  status->set_available(false);
  status->set_attached(false);
  status->set_last_error(-95);

  monitor::diagnostics::EvidenceBuilder builder;
  const auto evidence =
      builder.Build(info, std::chrono::system_clock::now());
  assert(evidence.size() == 1);
  assert(evidence.front().type ==
         monitor::diagnostics::EvidenceType::kDiagnosticCapabilityDegraded);
  monitor::diagnostics::RootCauseEngine engine;
  assert(engine.Evaluate(evidence).empty());
}

/** @brief 已 attach 但本轮 map 读取失败时不能伪装成无证据。 */
void TestProbeSnapshotReadFailureIsDegradedEvidence() {
  monitor::proto::MonitorInfo info;
  auto* status = info.mutable_diagnostic()->add_probe_status();
  status->set_probe("TCP");
  status->set_requested(true);
  status->set_available(true);
  status->set_attached(true);
  status->set_last_error(0);
  status->set_snapshot_ok(false);
  status->set_snapshot_error(-5);

  monitor::diagnostics::EvidenceBuilder builder;
  const auto evidence =
      builder.Build(info, std::chrono::system_clock::now());
  assert(evidence.size() == 1);
  assert(evidence.front().type ==
         monitor::diagnostics::EvidenceType::kDiagnosticCapabilityDegraded);
  assert(evidence.front().value == -5.0);
}

monitor::proto::ProbeRuntimeStatus* AddHealthyStatus(
    monitor::proto::DiagnosticSnapshot* diagnostic, const char* name) {
  auto* status = diagnostic->add_probe_status();
  status->set_probe(name);
  status->set_requested(true);
  status->set_available(true);
  status->set_attached(true);
  status->set_snapshot_ok(true);
  return status;
}

monitor::proto::MonitorInfo MakeProbePayload() {
  monitor::proto::MonitorInfo info;
  auto* diagnostic = info.mutable_diagnostic();
  const auto signal = [diagnostic](const char* metric, const char* unit) {
    auto* item = diagnostic->add_signals();
    item->set_metric(metric);
    item->set_value(50);
    item->set_unit(unit);
  };
  signal("tcp_retransmissions", "count");
  signal("block_io_avg_latency_ms", "ms");
  signal("scheduler_switches", "count");
  signal("scheduler_wakeups", "count");
  auto* oncpu = diagnostic->add_oncpu_profiles();
  oncpu->set_samples(10);
  oncpu->add_user_stack()->set_symbol("busy_loop");
  auto* offcpu = diagnostic->add_offcpu_profiles();
  offcpu->set_samples(10);
  offcpu->set_total_offcpu_ns(1000);
  offcpu->add_kernel_stack()->set_symbol("futex_wait");
  return info;
}

void TestProbeStatusGatesOnlyMatchingEvidence() {
  using monitor::diagnostics::EvidenceType;
  const std::array<const char*, 7> probes{
      "TCP", "BLOCK_IO", "SCHEDULER", "SCHEDULER", "ONCPU", "OFFCPU",
      "OFFCPU"};
  const std::array<EvidenceType, 7> types{
      EvidenceType::kTcpRetrans, EvidenceType::kBpfBlockLatency,
      EvidenceType::kSchedulerSwitches, EvidenceType::kSchedulerWakeups,
      EvidenceType::kOnCpuStack, EvidenceType::kOffCpuStack,
      EvidenceType::kLockWaitStack};

  monitor::diagnostics::EvidenceBuilder builder;
  const auto timestamp = std::chrono::system_clock::time_point{};
  // Omitted status is legal for old Worker versions. A healthy status likewise
  // leaves the data intact; a failed unrelated probe doesn't erase valid data.
  auto info = MakeProbePayload();
  auto evidence = builder.Build(info, timestamp);
  for (const auto type : types) assert(HasEvidence(evidence, type));

  for (const auto* probe : {"TCP", "BLOCK_IO", "SCHEDULER", "ONCPU", "OFFCPU"}) {
    info = MakeProbePayload();
    AddHealthyStatus(info.mutable_diagnostic(), probe);
    evidence = builder.Build(info, timestamp);
    for (const auto type : types) assert(HasEvidence(evidence, type));

    for (int failure = 0; failure < 6; ++failure) {
      info = MakeProbePayload();
      auto* status = AddHealthyStatus(info.mutable_diagnostic(), probe);
      switch (failure) {
        case 0: status->set_requested(false); break;
        case 1: status->set_available(false); break;
        case 2: status->set_attached(false); break;
        case 3: status->set_snapshot_ok(false); break;
        case 4: status->set_last_error(-5); break;
        case 5: status->set_snapshot_error(-5); break;
      }
      evidence = builder.Build(info, timestamp);
      for (std::size_t index = 0; index < types.size(); ++index) {
        const bool matches = std::string(probes[index]) == probe;
        assert(HasEvidence(evidence, types[index]) == !matches);
      }
      assert(HasEvidence(evidence, EvidenceType::kDiagnosticCapabilityDegraded) ==
             (failure != 0));
    }
  }
}

void TestContradictoryDuplicateProbeStatusFailsClosed() {
  using monitor::diagnostics::EvidenceType;
  monitor::diagnostics::EvidenceBuilder builder;
  for (const bool failed_first : {false, true}) {
    auto info = MakeProbePayload();
    auto* diagnostic = info.mutable_diagnostic();
    auto* first = AddHealthyStatus(diagnostic, "TCP");
    if (failed_first) first->set_snapshot_ok(false);
    auto* second = AddHealthyStatus(diagnostic, "TCP");
    if (!failed_first) second->set_snapshot_ok(false);
    const auto evidence = builder.Build(info, std::chrono::system_clock::now());
    assert(!HasEvidence(evidence, EvidenceType::kTcpRetrans));
    assert(HasEvidence(evidence, EvidenceType::kBpfBlockLatency));
    assert(HasEvidence(evidence, EvidenceType::kDiagnosticCapabilityDegraded));
  }
}

void TestFailedTcpProbeCannotCompleteNetworkRule() {
  auto info = MakeProbePayload();
  auto* net = info.add_net_info();
  net->set_rcv_packets_rate(120000);
  auto* softirq = info.add_soft_irq();
  softirq->set_net_rx(120000);
  softirq->set_sample_valid(true);
  auto* status = AddHealthyStatus(info.mutable_diagnostic(), "TCP");
  status->set_snapshot_ok(false);
  status->set_snapshot_error(-5);
  monitor::diagnostics::EvidenceBuilder builder;
  monitor::diagnostics::RootCauseEngine engine;
  const auto evidence = builder.Build(info, std::chrono::system_clock::now());
  assert(!HasCause(engine.Evaluate(evidence),
                   monitor::diagnostics::RootCauseType::kNetworkStackPressure));
}

void TestMalformedDiagnosticSignalIsNotEvidence() {
  using monitor::diagnostics::EvidenceType;
  const std::array<EvidenceType, 4> types{
      EvidenceType::kTcpRetrans, EvidenceType::kBpfBlockLatency,
      EvidenceType::kSchedulerSwitches, EvidenceType::kSchedulerWakeups};
  monitor::diagnostics::EvidenceBuilder builder;
  const auto timestamp = std::chrono::system_clock::time_point{};

  // A corrupt metric must not affect otherwise valid companion evidence.
  for (int index = 0; index < static_cast<int>(types.size()); ++index) {
    for (const double value : {-1.0, std::numeric_limits<double>::quiet_NaN(),
                               std::numeric_limits<double>::infinity(),
                               -std::numeric_limits<double>::infinity()}) {
      auto info = MakeProbePayload();
      info.mutable_diagnostic()->mutable_signals(index)->set_value(value);
      const auto evidence = builder.Build(info, timestamp);
      for (std::size_t other = 0; other < types.size(); ++other) {
        assert(HasEvidence(evidence, types[other]) ==
               (other != static_cast<std::size_t>(index)));
      }
    }
    for (const double score : {-0.1, 1.1, std::numeric_limits<double>::quiet_NaN(),
                               std::numeric_limits<double>::infinity()}) {
      auto info = MakeProbePayload();
      info.mutable_diagnostic()->mutable_signals(index)->set_anomaly_score(score);
      assert(!HasEvidence(builder.Build(info, timestamp), types[index]));
    }
    for (const auto* unit : {"", "unknown", "events/s", "s"}) {
      auto info = MakeProbePayload();
      info.mutable_diagnostic()->mutable_signals(index)->set_unit(unit);
      assert(!HasEvidence(builder.Build(info, timestamp), types[index]));
    }

    auto wrong_unit = MakeProbePayload();
    wrong_unit.mutable_diagnostic()->mutable_signals(index)->set_unit(
        index == 1 ? "count" : "ms");
    assert(!HasEvidence(builder.Build(wrong_unit, timestamp), types[index]));

    auto fractional = MakeProbePayload();
    fractional.mutable_diagnostic()->mutable_signals(index)->set_value(1.5);
    assert(HasEvidence(builder.Build(fractional, timestamp), types[index]) ==
           (index == 1));  // latency is fractional; counters are not.
  }
}

void TestZeroValuedProbeMetricsRemainEvidence() {
  using monitor::diagnostics::EvidenceType;
  auto info = MakeProbePayload();
  for (auto& signal : *info.mutable_diagnostic()->mutable_signals()) {
    signal.set_value(0.0);
    signal.set_anomaly_score(0.0);
  }
  monitor::diagnostics::EvidenceBuilder builder;
  monitor::diagnostics::RootCauseEngine engine;
  const auto evidence = builder.Build(info, std::chrono::system_clock::now());
  for (const auto type : {EvidenceType::kTcpRetrans, EvidenceType::kBpfBlockLatency,
                           EvidenceType::kSchedulerSwitches,
                           EvidenceType::kSchedulerWakeups}) {
    assert(HasEvidence(evidence, type));
    for (const auto& item : evidence) {
      if (item.type == type) {
        assert(item.value == 0.0 && std::isfinite(item.severity));
      }
    }
  }
  assert(!HasCause(engine.Evaluate(evidence),
                   monitor::diagnostics::RootCauseType::kNetworkStackPressure));
}

void TestProfileEvidenceRequiresPositiveSamplesAndMeaningfulFrames() {
  using monitor::diagnostics::EvidenceType;
  monitor::diagnostics::EvidenceBuilder builder;
  const auto timestamp = std::chrono::system_clock::time_point{};
  for (int failure = 0; failure < 4; ++failure) {
    auto info = MakeProbePayload();
    auto* oncpu = info.mutable_diagnostic()->mutable_oncpu_profiles(0);
    auto* offcpu = info.mutable_diagnostic()->mutable_offcpu_profiles(0);
    switch (failure) {
      case 0:
        oncpu->set_samples(0);
        offcpu->set_samples(0);
        break;
      case 1:
        offcpu->set_total_offcpu_ns(0);
        break;
      case 2:
        oncpu->clear_user_stack();
        offcpu->clear_kernel_stack();
        oncpu->add_user_stack();   // empty default protobuf frame
        offcpu->add_kernel_stack();
        break;
      case 3:
        oncpu->clear_user_stack();
        offcpu->clear_kernel_stack();
        oncpu->add_user_stack()->set_address(0x1234);
        offcpu->add_kernel_stack()->set_address(0x5678);
        break;
    }
    const auto evidence = builder.Build(info, timestamp);
    assert(HasEvidence(evidence, EvidenceType::kOnCpuStack) ==
           (failure == 1 || failure == 3));
    assert(HasEvidence(evidence, EvidenceType::kOffCpuStack) == (failure == 3));
    assert(!HasEvidence(evidence, EvidenceType::kLockWaitStack));
  }
}

void TestMixedProfilesAggregateOnlyValidEntries() {
  using monitor::diagnostics::EvidenceType;
  auto info = MakeProbePayload();
  auto* diagnostic = info.mutable_diagnostic();
  // Keep the valid legacy symbol-only entries; empty or zero-sample entries
  // must not inflate either the profile totals or lock-wait contribution.
  auto* empty_oncpu = diagnostic->add_oncpu_profiles();
  empty_oncpu->set_samples(200);
  empty_oncpu->add_kernel_stack();
  auto* zero_offcpu = diagnostic->add_offcpu_profiles();
  zero_offcpu->set_total_offcpu_ns(5000);
  zero_offcpu->add_kernel_stack()->set_symbol("futex_wait");
  auto* empty_offcpu = diagnostic->add_offcpu_profiles();
  empty_offcpu->set_samples(10);
  empty_offcpu->set_total_offcpu_ns(6000);
  empty_offcpu->add_kernel_stack();
  monitor::diagnostics::EvidenceBuilder builder;
  const auto evidence = builder.Build(info, std::chrono::system_clock::now());
  assert(HasEvidence(evidence, EvidenceType::kOnCpuStack));
  assert(HasEvidence(evidence, EvidenceType::kOffCpuStack));
  assert(HasEvidence(evidence, EvidenceType::kLockWaitStack));
  for (const auto& item : evidence) {
    if (item.type == EvidenceType::kOnCpuStack) assert(item.value == 10);
    if (item.type == EvidenceType::kOffCpuStack ||
        item.type == EvidenceType::kLockWaitStack) {
      assert(item.value == 1000);
    }
  }
}

void TestEvidenceDetailsDistinguishCumulativeProbeValuesFromRates() {
  using monitor::diagnostics::EvidenceType;
  monitor::diagnostics::EvidenceBuilder builder;
  const auto evidence = builder.Build(MakeProbePayload(),
                                      std::chrono::system_clock::now());
  for (const auto& item : evidence) {
    switch (item.type) {
      case EvidenceType::kTcpRetrans:
      case EvidenceType::kSchedulerSwitches:
      case EvidenceType::kSchedulerWakeups:
        assert(item.unit == "count");
        assert(item.detail.find("since attach") != std::string::npos);
        assert(item.detail.find("not interval rate") != std::string::npos);
        break;
      case EvidenceType::kBpfBlockLatency:
        assert(item.unit == "ms");
        assert(item.detail.find("mean latency since attach") != std::string::npos);
        break;
      case EvidenceType::kOnCpuStack:
        assert(item.unit == "samples");
        assert(item.detail.find("not CPU utilization") != std::string::npos);
        break;
      case EvidenceType::kOffCpuStack:
      case EvidenceType::kLockWaitStack:
        assert(item.unit == "ns");
        assert(item.detail.find("session cumulative") != std::string::npos);
        break;
      default:
        break;
    }
  }
}

monitor::proto::MonitorInfo MakeNetworkPressureBaseInfo() {
  monitor::proto::MonitorInfo info;
  auto* net = info.add_net_info();
  net->set_rcv_packets_rate(120000);
  net->set_sample_valid(true);
  auto* softirq = info.add_soft_irq();
  softirq->set_net_rx(120000);
  softirq->set_sample_valid(true);
  return info;
}

void TestNetworkRuleTcpCandidateOrderPermutation() {
  using monitor::diagnostics::EvidenceType;
  using monitor::diagnostics::RootCauseType;
  monitor::diagnostics::EvidenceBuilder builder;
  monitor::diagnostics::RootCauseEngine engine;
  std::array<int, 3> values{0, 2, 7};
  do {
    auto info = MakeNetworkPressureBaseInfo();
    auto* diagnostic = info.mutable_diagnostic();
    AddHealthyStatus(diagnostic, "TCP");
    for (const int value : values) {
      auto* signal = diagnostic->add_signals();
      signal->set_metric("tcp_retransmissions");
      signal->set_unit("count");
      signal->set_value(value);
      signal->set_target("pid:" + std::to_string(value));
    }
    const auto evidence = builder.Build(info, std::chrono::system_clock::now());
    const auto causes = engine.Evaluate(evidence);
    const auto match = std::find_if(causes.begin(), causes.end(),
                                    [](const auto& cause) {
      return cause.type == RootCauseType::kNetworkStackPressure;
    });
    assert(match != causes.end());
    assert(std::abs(match->confidence - 1.0) < 1e-12);
    assert(match->evidence_ids.size() == 3);  // one TCP contribution only
    for (const auto& item : evidence) {
      if (item.type != EvidenceType::kTcpRetrans) continue;
      const bool selected = std::find(match->evidence_ids.begin(),
                                      match->evidence_ids.end(), item.id) !=
                            match->evidence_ids.end();
      assert(selected == (item.target == "pid:7"));
    }
  } while (std::next_permutation(values.begin(), values.end()));
}

void TestNetworkRuleTcpCandidateTieBreakAndInvalidValues() {
  using monitor::diagnostics::Evidence;
  using monitor::diagnostics::EvidenceType;
  using monitor::diagnostics::RootCauseType;
  monitor::diagnostics::EvidenceBuilder builder;
  monitor::diagnostics::RootCauseEngine engine;
  const auto timestamp = std::chrono::system_clock::time_point{};
  const auto base = builder.Build(MakeNetworkPressureBaseInfo(), timestamp);
  const auto tcp = [timestamp](const char* id, double value, double severity) {
    return Evidence{id, EvidenceType::kTcpRetrans, "DiagnosticSnapshot", "task",
                    value, "count", severity, timestamp, "cumulative"};
  };

  // Same value prefers stronger severity, then stable lexical ID. Malformed
  // direct Evidence inputs must not mask or replace a valid positive match.
  const std::vector<Evidence> candidates{
      tcp("weak", 7.0, 0.1), tcp("z", 7.0, 0.8), tcp("a", 7.0, 0.8),
      tcp("nonfinite", std::numeric_limits<double>::infinity(), 0.9),
      tcp("bad-score", 99.0, std::numeric_limits<double>::infinity())};
  std::array<int, 5> order{0, 1, 2, 3, 4};
  do {
    auto evidence = base;
    for (const int index : order) evidence.push_back(candidates[index]);
    const auto causes = engine.Evaluate(evidence);
    assert(causes.size() == 1);
    assert(causes[0].type == RootCauseType::kNetworkStackPressure);
    assert(causes[0].evidence_ids.size() == 3);
    assert(causes[0].evidence_ids.back() == "a");
  } while (std::next_permutation(order.begin(), order.end()));

  // PPS and NET_RX/TX softirq are high, yet known zero/invalid retransmissions
  // cannot complete the three-signal rule.
  auto evidence = base;
  evidence.push_back(tcp("zero1", 0.0, 0.0));
  evidence.push_back(tcp("zero2", 0.0, 1.0));
  assert(!HasCause(engine.Evaluate(evidence), RootCauseType::kNetworkStackPressure));
  evidence.push_back(tcp("negative", -5.0, 1.0));
  evidence.push_back(tcp("nan", std::numeric_limits<double>::quiet_NaN(), 1.0));
  evidence.push_back(candidates[3]);
  evidence.push_back(candidates[4]);
  assert(!HasCause(engine.Evaluate(evidence), RootCauseType::kNetworkStackPressure));

  evidence.push_back(tcp("valid", 7.0, 0.0));
  for (const auto required : {EvidenceType::kNetPps, EvidenceType::kSoftirqNetRx}) {
    auto missing = evidence;
    missing.erase(std::remove_if(missing.begin(), missing.end(),
                                 [required](const auto& item) {
      return item.type == required;
    }), missing.end());
    assert(!HasCause(engine.Evaluate(missing), RootCauseType::kNetworkStackPressure));
  }
}

/** @brief 验证单个 incident 持久化失败会保持 degraded 状态。 */
void TestPersistenceFailureRemainsDegradedAfterOtherSuccess() {
  monitor::DiagnosticPersistenceState state;
  state.SetInitialized(true);
  state.RecordSave(100, false);
  state.RecordSave(200, true);
  assert(state.IsDegraded());
  state.RecordSave(100, true);
  assert(!state.IsDegraded());
}

/** @brief 验证未初始化 MySQL 时内存路径不累积伪 pending incident。 */
void TestMemoryOnlyPersistenceDoesNotAccumulatePendingIncidents() {
  monitor::DiagnosticPersistenceState state;
  state.SetInitialized(false);
  state.RecordSave(1, false);
  state.RecordSave(2, false);
  state.RecordSave(3, false);
  state.SetInitialized(true);
  assert(!state.IsDegraded());
}

/** @brief 验证 MySQL timeout 配置解析边界。 */
void TestMysqlTimeoutParsing() {
  assert(monitor::ParseMysqlTimeoutSeconds("5").value() == 5);
  assert(monitor::ParseMysqlTimeoutSeconds("0") == std::nullopt);
  assert(monitor::ParseMysqlTimeoutSeconds("-1") == std::nullopt);
  assert(monitor::ParseMysqlTimeoutSeconds("not-a-number") == std::nullopt);
  assert(monitor::ParseMysqlTimeoutSeconds("4294967296") == std::nullopt);
}

void TestEvidenceTypeRoundTripAndUnknownHandling() {
  constexpr std::array<monitor::diagnostics::EvidenceType, 22> kTypes{
      monitor::diagnostics::EvidenceType::kCpuUsage,
      monitor::diagnostics::EvidenceType::kRunQueue,
      monitor::diagnostics::EvidenceType::kIoWait,
      monitor::diagnostics::EvidenceType::kDiskUtil,
      monitor::diagnostics::EvidenceType::kDiskLatency,
      monitor::diagnostics::EvidenceType::kBpfBlockLatency,
      monitor::diagnostics::EvidenceType::kNetPps,
      monitor::diagnostics::EvidenceType::kTcpRetrans,
      monitor::diagnostics::EvidenceType::kSoftirqNetRx,
      monitor::diagnostics::EvidenceType::kSchedulerSwitches,
      monitor::diagnostics::EvidenceType::kSchedulerWakeups,
      monitor::diagnostics::EvidenceType::kDiagnosticCapabilityDegraded,
      monitor::diagnostics::EvidenceType::kMemoryAvailable,
      monitor::diagnostics::EvidenceType::kOnCpuStack,
      monitor::diagnostics::EvidenceType::kOffCpuStack,
      monitor::diagnostics::EvidenceType::kLockWaitStack,
      monitor::diagnostics::EvidenceType::kHealthAnomalySignal,
      monitor::diagnostics::EvidenceType::kHealthCpuSignal,
      monitor::diagnostics::EvidenceType::kHealthMemorySignal,
      monitor::diagnostics::EvidenceType::kHealthDiskSignal,
      monitor::diagnostics::EvidenceType::kHealthNetworkSignal,
      monitor::diagnostics::EvidenceType::kHealthSchedulerSignal};
  for (const auto type : kTypes) {
    const auto parsed = monitor::diagnostics::ParseEvidenceType(
        monitor::diagnostics::EvidenceTypeName(type));
    assert(parsed.has_value());
    assert(*parsed == type);
  }
  assert(!monitor::diagnostics::ParseEvidenceType("not-a-real-evidence"));
}

}  // namespace

int main() {
  TestCpuEvidenceUsesPeakCore();
  TestCpuRuleRequiresMultipleSignals();
  TestDiskRuleAndIncidentStore();
  TestNetworkEvidenceRequiresAllSignals();
  TestEvidenceUsesPerCpuLoadAndSoftIrq();
  TestEmptyProfilesDoNotBecomeStackEvidence();
  TestLockContentionRequiresLockWaitStack();
  TestDiskWaitDoesNotBecomeLockContention();
  TestProbeCapabilityDegradedEvidence();
  TestProbeSnapshotReadFailureIsDegradedEvidence();
  TestProbeStatusGatesOnlyMatchingEvidence();
  TestContradictoryDuplicateProbeStatusFailsClosed();
  TestFailedTcpProbeCannotCompleteNetworkRule();
  TestNetworkRuleTcpCandidateOrderPermutation();
  TestNetworkRuleTcpCandidateTieBreakAndInvalidValues();
  TestMalformedDiagnosticSignalIsNotEvidence();
  TestZeroValuedProbeMetricsRemainEvidence();
  TestProfileEvidenceRequiresPositiveSamplesAndMeaningfulFrames();
  TestMixedProfilesAggregateOnlyValidEntries();
  TestEvidenceDetailsDistinguishCumulativeProbeValuesFromRates();
  TestPersistenceFailureRemainsDegradedAfterOtherSuccess();
  TestMemoryOnlyPersistenceDoesNotAccumulatePendingIncidents();
  TestMysqlTimeoutParsing();
  TestEvidenceTypeRoundTripAndUnknownHandling();
  return 0;
}
