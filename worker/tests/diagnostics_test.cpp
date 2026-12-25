/**
 * @file diagnostics_test.cpp
 * @brief 验证 Worker 异常评分、状态机、Probe、profiling 和发送队列。
 *
 * 这些测试覆盖 NORMAL -> SUSPECT -> DIAGNOSTIC -> PROFILING -> COOLDOWN
 * 的连续样本语义，以及 ENABLE_EBPF 不可用时的显式降级状态。
 */

#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <set>
#include <sstream>
#include <thread>
#include <utility>

#include "diagnostics/anomaly_detector.h"
#include "diagnostics/observability_config.h"
#include "diagnostics/observability_state.h"
#include "diagnostics/probe_controller.h"
#include "diagnostics/probe_experiment_log.h"
#include "diagnostics/remote_health_feedback.h"
#include "diagnostics/profile_session.h"
#include "diagnostics/symbolizer.h"
#include "perf/perf_log.h"
#include "rpc/monitor_send_queue.h"

namespace {

using monitor::diagnostics::AnomalyDetector;
using monitor::diagnostics::AnomalyResult;
using monitor::diagnostics::DiagnosticSnapshot;
using monitor::diagnostics::DiagnosticProbeMode;
using monitor::diagnostics::ObservabilityConfig;
using monitor::diagnostics::ObservabilityState;
using monitor::diagnostics::ObservabilityStateMachine;
using monitor::diagnostics::ProbeController;
using monitor::diagnostics::ProbeKind;
using monitor::diagnostics::ProfileSession;
using monitor::diagnostics::ProfileType;
using monitor::diagnostics::Symbolizer;

/** @brief 构造基础异常评估输入。 */
monitor::proto::MonitorInfo MakeBaseInfo() {
  monitor::proto::MonitorInfo info;
  auto* cpu = info.add_cpu_stat();
  cpu->set_cpu_percent(20.0);
  cpu->set_io_wait_percent(2.0);
  cpu->set_soft_irq_percent(1.0);
  cpu->set_sample_valid(true);
  info.mutable_cpu_load()->set_load_avg_1(0.5);
  info.mutable_cpu_load()->set_sample_valid(true);
  info.mutable_mem_info()->set_used_percent(40.0);
  info.mutable_mem_info()->set_sample_valid(true);
  auto* disk = info.add_disk_info();
  disk->set_util_percent(15.0);
  disk->set_avg_read_latency_ms(1.0);
  disk->set_avg_write_latency_ms(1.0);
  disk->set_sample_valid(true);
  auto* net = info.add_net_info();
  net->set_rcv_packets_rate(10.0);
  net->set_send_packets_rate(10.0);
  net->set_sample_valid(true);
  auto* softirq = info.add_soft_irq();
  softirq->set_net_rx(10);
  softirq->set_net_tx(10);
  softirq->set_sample_valid(true);
  return info;
}

AnomalyResult HighAnomaly() {
  AnomalyResult result;
  result.overall_score = 1.0;
  result.should_diagnose = true;
  result.should_profile = true;
  return result;
}

AnomalyResult Recovery() { return {}; }

/** @brief 验证阈值归一化、逐核最大值和 profile/diagnose 建议。 */
void TestAnomalyDetector() {
  AnomalyDetector detector;
  const auto normal = detector.Evaluate(MakeBaseInfo());
  assert(normal.overall_score < 0.6);
  assert(!normal.should_diagnose);

  auto cpu_info = MakeBaseInfo();
  cpu_info.mutable_cpu_stat(0)->set_cpu_percent(92.0);
  cpu_info.mutable_cpu_load()->set_load_avg_1(8.0);
  const auto cpu = detector.Evaluate(cpu_info);
  assert(cpu.should_diagnose);
  assert(cpu.should_profile);

  auto load_info = MakeBaseInfo();
  for (int index = 0; index < 7; ++index) {
    auto* cpu = load_info.add_cpu_stat();
    cpu->set_cpu_percent(20.0);
    cpu->set_sample_valid(true);
  }
  load_info.mutable_cpu_load()->set_load_avg_1(4.0);
  const auto load_result = detector.Evaluate(load_info);
  bool saw_load_per_cpu = false;
  for (const auto& signal : load_result.signals) {
    if (signal.metric == "load_per_cpu") {
      assert(signal.value == 0.5);
      saw_load_per_cpu = true;
    }
  }
  assert(saw_load_per_cpu);

  auto hot_core_info = MakeBaseInfo();
  hot_core_info.mutable_cpu_stat(0)->set_cpu_percent(20.0);
  auto* hot_core = hot_core_info.add_cpu_stat();
  hot_core->set_cpu_name("cpu1");
  hot_core->set_cpu_percent(95.0);
  hot_core->set_io_wait_percent(2.0);
  hot_core->set_soft_irq_percent(1.0);
  hot_core->set_sample_valid(true);
  const auto hot_core_result = detector.Evaluate(hot_core_info);
  assert(hot_core_result.should_diagnose);
  assert(hot_core_result.should_profile);
  bool saw_peak_cpu = false;
  for (const auto& signal : hot_core_result.signals) {
    if (signal.metric == "cpu_percent") {
      assert(signal.value == 95.0);
      saw_peak_cpu = true;
    }
  }
  assert(saw_peak_cpu);

  auto disk_info = MakeBaseInfo();
  disk_info.mutable_cpu_stat(0)->set_io_wait_percent(30.0);
  disk_info.mutable_disk_info(0)->set_util_percent(95.0);
  disk_info.mutable_disk_info(0)->set_avg_read_latency_ms(40.0);
  const auto disk = detector.Evaluate(disk_info);
  assert(disk.overall_score >= 0.8);
}

/** @brief 验证异常状态按连续样本和 profiling 时限推进。 */
void TestProbeExperimentOptions() {
  ObservabilityConfig config;
  assert(config.ApplyProbeExperimentOptions(nullptr, nullptr));
  assert(config.probe_mode == DiagnosticProbeMode::kAdaptive);
  assert(config.stack_profiling_enabled);
  assert(config.IsValid());
  assert(config.IsProbeModeSupported(false));

  assert(config.ApplyProbeExperimentOptions("always-on", "1"));
  assert(config.probe_mode == DiagnosticProbeMode::kAlwaysOn);
  assert(!config.stack_profiling_enabled);
  assert(config.IsValid());
  assert(config.IsProbeModeSupported(true));
  assert(!config.IsProbeModeSupported(false));
  assert(std::string(monitor::diagnostics::DiagnosticProbeModeName(config.probe_mode)) ==
         "always-on");

  for (const auto* invalid : {"", "Adaptive", "always_on", "adaptive "}) {
    assert(!config.ApplyProbeExperimentOptions(invalid, nullptr));
    assert(!config.IsValid());
    assert(!config.IsProbeModeSupported(true));
  }

  for (const auto* invalid : {"", "true", "2", "0 "}) {
    assert(!config.ApplyProbeExperimentOptions("adaptive", invalid));
    assert(!config.IsValid());
  }
  assert(config.ApplyProbeExperimentOptions("adaptive", "0"));
  assert(config.IsValid());
  assert(config.stack_profiling_enabled);
}

void TestStateMachineTransitions() {
  ObservabilityConfig config;
  assert(config.IsValid());
  ObservabilityStateMachine machine(config);
  const auto start = ObservabilityStateMachine::Clock::now();

  machine.Update(HighAnomaly(), start);
  assert(machine.state() == ObservabilityState::kNormal);
  machine.Update(HighAnomaly(), start + std::chrono::seconds(1));
  assert(machine.state() == ObservabilityState::kSuspect);
  machine.Update(HighAnomaly(), start + std::chrono::seconds(2));
  machine.Update(HighAnomaly(), start + std::chrono::seconds(3));
  assert(machine.state() == ObservabilityState::kDiagnostic);
  machine.Update(HighAnomaly(), start + std::chrono::seconds(4));
  assert(machine.state() == ObservabilityState::kProfiling);
  assert(machine.CurrentIntervalMs() == config.diagnostic_interval_ms);

  machine.Update(HighAnomaly(), start + std::chrono::seconds(20));
  assert(machine.state() == ObservabilityState::kCooldown);
  machine.Update(HighAnomaly(), start + std::chrono::seconds(21));
  assert(machine.state() == ObservabilityState::kCooldown);
  machine.Update(HighAnomaly(), start + std::chrono::seconds(51));
  assert(machine.state() == ObservabilityState::kCooldown);
  machine.Update(HighAnomaly(), start + std::chrono::seconds(52));
  assert(machine.state() == ObservabilityState::kDiagnostic);

  machine.Update(HighAnomaly(), start + std::chrono::seconds(53));
  assert(machine.state() == ObservabilityState::kProfiling);
  machine.Update(Recovery(), start + std::chrono::seconds(54));
  assert(machine.state() == ObservabilityState::kCooldown);
  machine.Update(Recovery(), start + std::chrono::seconds(55));
  machine.Update(Recovery(), start + std::chrono::seconds(83));
  machine.Update(Recovery(), start + std::chrono::seconds(84));
  assert(machine.state() == ObservabilityState::kNormal);
  assert(machine.CurrentIntervalMs() == config.normal_interval_ms);
}

/** @brief 验证恢复也需要连续样本并经过 cooldown。 */
void TestRecoveryHysteresis() {
  ObservabilityStateMachine machine;
  const auto start = ObservabilityStateMachine::Clock::now();
  machine.Update(HighAnomaly(), start);
  machine.Update(HighAnomaly(), start + std::chrono::seconds(1));
  assert(machine.state() == ObservabilityState::kSuspect);
  machine.Update(Recovery(), start + std::chrono::seconds(2));
  machine.Update(Recovery(), start + std::chrono::seconds(3));
  assert(machine.state() == ObservabilityState::kSuspect);
  machine.Update(Recovery(), start + std::chrono::seconds(4));
  assert(machine.state() == ObservabilityState::kNormal);
}

/** @brief 验证各状态所需 Probe 集合、重试和 unavailable 语义。 */
void TestProbeController() {
  ProbeController controller;
  assert(controller.Apply(ObservabilityState::kNormal));
  assert(controller.DesiredProbes().empty());
  assert(controller.ApplyCount() == 1);
  assert(controller.Apply(ObservabilityState::kNormal));
  assert(controller.ApplyCount() == 1);
  assert(!controller.Apply(ObservabilityState::kSuspect));
  assert(controller.DesiredProbes().count(ProbeKind::kTcp) == 1);
  assert(controller.DesiredProbes().count(ProbeKind::kBlockIo) == 1);
  assert(!controller.Apply(ObservabilityState::kSuspect));
  assert(controller.ApplyCount() == 2);
  assert(!controller.Apply(ObservabilityState::kDiagnostic));
  assert(controller.DesiredProbes().count(ProbeKind::kScheduler) == 1);
  assert(!controller.Apply(ObservabilityState::kCooldown));
  assert(controller.DesiredProbes().count(ProbeKind::kTcp) == 1);
  assert(controller.DesiredProbes().count(ProbeKind::kBlockIo) == 1);
  assert(controller.DesiredProbes().count(ProbeKind::kScheduler) == 1);
  DiagnosticSnapshot snapshot;
  assert(!controller.CollectSnapshot(&snapshot));
  assert(!controller.Status(ProbeKind::kTcp).attached);
  assert(!controller.Status(ProbeKind::kTcp).snapshot_ok);

  const auto start = ProfileSession::Clock::now();
  assert(!controller.Apply(ObservabilityState::kProfiling, ProfileType::kOnCpu,
                           start));
  assert(controller.DesiredProbes().count(ProbeKind::kOnCpuProfile) == 1);
  assert(!controller.Apply(ObservabilityState::kProfiling, ProfileType::kOnCpu,
                           start + std::chrono::seconds(31)));
  assert(controller.DesiredProbes().count(ProbeKind::kOnCpuProfile) == 0);
}

// Port the policy comparison from the earlier eefbb28 experiment. This
// unprivileged target verifies requested state only: no attach or savings claim.
void TestAlwaysOnProbeBaseline() {
  const std::set<ProbeKind> diagnostic_probes{
      ProbeKind::kTcp, ProbeKind::kBlockIo, ProbeKind::kScheduler};

  ProbeController adaptive;
  assert(!adaptive.Apply(ObservabilityState::kDiagnostic));
  assert(adaptive.DesiredProbes() == diagnostic_probes);

  ProbeController always_on({}, 49, 30, DiagnosticProbeMode::kAlwaysOn);
  assert(!always_on.Apply(ObservabilityState::kNormal));
  assert(always_on.DesiredProbes() == diagnostic_probes);
  assert(always_on.Status(ProbeKind::kTcp).requested);
  assert(!always_on.Status(ProbeKind::kTcp).attached);
  for (const auto state : {ObservabilityState::kSuspect,
                           ObservabilityState::kDiagnostic,
                           ObservabilityState::kCooldown}) {
    assert(!always_on.Apply(state));
    assert(always_on.DesiredProbes() == diagnostic_probes);
  }

  const auto start = ProfileSession::Clock::now();
  assert(!always_on.Apply(ObservabilityState::kProfiling, ProfileType::kOffCpu, start));
  assert(always_on.DesiredProbes().count(ProbeKind::kOffCpuProfile) == 1);
  assert(!always_on.Apply(ObservabilityState::kProfiling, ProfileType::kOffCpu,
                          start + std::chrono::seconds(31)));
  assert(always_on.DesiredProbes() == diagnostic_probes);
  assert(!always_on.Apply(ObservabilityState::kNormal));
  assert(always_on.DesiredProbes() == diagnostic_probes);

  ProbeController isolated({}, 49, 30, DiagnosticProbeMode::kAlwaysOn, false);
  assert(!isolated.Apply(ObservabilityState::kProfiling));
  assert(isolated.DesiredProbes() == diagnostic_probes);
  assert(!isolated.Status(ProbeKind::kOnCpuProfile).requested);
  assert(!isolated.Status(ProbeKind::kOffCpuProfile).requested);

  always_on.Reset();
  assert(always_on.DesiredProbes().empty());
  for (const auto kind : diagnostic_probes) {
    assert(!always_on.Status(kind).requested);
    assert(!always_on.Status(kind).attached);
  }
  // Stop is idempotent; restarting the same baseline can request probes again.
  always_on.Reset();
  assert(!always_on.Apply(ObservabilityState::kNormal));
  assert(always_on.DesiredProbes() == diagnostic_probes);
}

// Validate the shared writer without requiring a live probe or fabricating
// experiment measurements. Three producers mimic sample, lifecycle and RPC logs.
void TestConcurrentExperimentRecords() {
  std::ostringstream capture;
  auto* original = std::cout.rdbuf(capture.rdbuf());
  const auto writer = [](const std::string& source) {
    for (int i = 0; i < 50; ++i) {
      monitor::diagnostics::WriteProbeExperimentRecord(
          source + " sequence=" + std::to_string(i));
    }
  };
  std::thread sample(writer, "[sample]");
  std::thread lifecycle(writer, "[lifecycle]");
  std::thread rpc(writer, "[rpc]");
  sample.join();
  lifecycle.join();
  rpc.join();
  std::cout.rdbuf(original);

  std::set<std::string> records;
  std::size_t count = 0;
  std::string line;
  std::istringstream input(capture.str());
  while (std::getline(input, line)) {
    ++count;
    records.insert(line);
  }
  assert(count == 150);
  assert(records.size() == count);
  for (const auto* source : {"[sample]", "[lifecycle]", "[rpc]"}) {
    for (int i = 0; i < 50; ++i) {
      assert(records.count(std::string(source) + " sequence=" +
                           std::to_string(i)) == 1);
    }
  }
}

/** @brief 验证 profiling session start/expire/close 幂等行为。 */
void TestProfileSession() {
  bool detached = false;
  ProfileSession session(1, ProfileType::kOnCpu, std::chrono::seconds(2),
                         std::nullopt, [&] { detached = true; });
  const auto start = ProfileSession::Clock::now();
  session.Start(start);
  assert(session.active());
  assert(!session.Expired(start + std::chrono::seconds(1)));
  assert(session.Expired(start + std::chrono::seconds(2)));
  session.Close();
  assert(!session.active());
  assert(detached);
}

/** @brief 验证符号文件不可读时回退为地址文本。 */
void TestSymbolizerFallback() {
  Symbolizer symbolizer;
  assert(!symbolizer.LoadKernelSymbols("missing-kallsyms"));
  assert(symbolizer.SymbolizeKernel(0x1234) == "0x1234");
  assert(!symbolizer.SymbolizeUser(1, 0x1234).empty());

  const auto symbols_path =
      std::filesystem::temp_directory_path() / "kernscope-kallsyms-test.txt";
  {
    std::ofstream output(symbols_path);
    output << "1000 T test_symbol\n";
  }
  Symbolizer loaded;
  assert(loaded.LoadKernelSymbols(symbols_path.string()));
  assert(loaded.SymbolizeKernel(0x1010) == "test_symbol+0x10");
  std::filesystem::remove(symbols_path);
}

/** @brief 验证可读 stack frame 被保留用于 protobuf/evidence。 */
void TestProfileStackFrames() {
  monitor::diagnostics::OnCpuProfileSample sample;
  sample.user_stack_id = -1;
  sample.kernel_stack_id = -1;
  assert(sample.user_stack.empty());
  assert(sample.kernel_stack.empty());

  monitor::proto::ProfileEntry entry;
  entry.set_user_stack_id(sample.user_stack_id);
  entry.set_kernel_stack_id(sample.kernel_stack_id);
  auto* user_frame = entry.add_user_stack();
  user_frame->set_address(0x1234);
  user_frame->set_symbol("module+0x34");
  auto* kernel_frame = entry.add_kernel_stack();
  kernel_frame->set_address(0x5678);
  kernel_frame->set_symbol("schedule+0x78");
  assert(entry.user_stack_size() == 1);
  assert(entry.kernel_stack_size() == 1);
}

/** @brief 验证 Probe runtime status 的 requested/available/attached 字段。 */
void TestProbeRuntimeStatusProto() {
  monitor::proto::DiagnosticSnapshot diagnostic;
  auto* status = diagnostic.add_probe_status();
  status->set_probe("TCP");
  status->set_requested(true);
  status->set_available(false);
  status->set_attached(false);
  status->set_last_error(-95);
  status->set_snapshot_ok(false);
  status->set_snapshot_error(-95);
  assert(diagnostic.probe_status_size() == 1);
  assert(diagnostic.probe_status(0).requested());
  assert(!diagnostic.probe_status(0).available());
  assert(diagnostic.probe_status(0).last_error() == -95);
  assert(!diagnostic.probe_status(0).snapshot_ok());
  assert(diagnostic.probe_status(0).snapshot_error() == -95);
}

/** @brief 验证诊断消息优先于普通基础指标保留。 */
void TestMonitorSendQueuePriority() {
  monitor::MonitorSendQueue queue(2, 1024);
  queue.Open();

  monitor::proto::MonitorInfo base_one;
  base_one.set_name("base-one");
  monitor::proto::MonitorInfo base_two;
  base_two.set_name("base-two");
  monitor::proto::MonitorInfo diagnostic;
  diagnostic.set_name("diagnostic");
  diagnostic.mutable_diagnostic()->set_state(
      monitor::proto::OBSERVABILITY_DIAGNOSTIC);

  assert(queue.Push(std::move(base_one)));
  assert(queue.Push(std::move(base_two)));
  assert(queue.Push(std::move(diagnostic)));
  assert(queue.dropped_count() == 1);

  monitor::proto::MonitorInfo output;
  assert(queue.Pop(&output));
  assert(output.name() == "base-two");
  queue.Close();
  assert(queue.Pop(&output));
  assert(output.name() == "diagnostic");
  assert(!queue.Pop(&output));

  monitor::MonitorSendQueue byte_limited(2, 1);
  byte_limited.Open();
  monitor::proto::MonitorInfo oversized;
  oversized.set_name("x");
  assert(!byte_limited.Push(std::move(oversized)));
  assert(byte_limited.dropped_count() == 1);
  byte_limited.Close();

  monitor::MonitorSendQueue drain(2, 1024);
  drain.Open();
  monitor::proto::MonitorInfo pending;
  pending.set_name("pending");
  assert(drain.Push(std::move(pending)));
  drain.Close();
  assert(drain.Pop(&output));
  assert(output.name() == "pending");
  assert(!drain.Pop(&output));
}

void TestMonitorSendQueueQueueWaitUsesSteadyClock() {
  monitor::MonitorSendQueue queue(2, 1024);
  queue.Open();
  monitor::proto::MonitorInfo info;
  info.set_name("queue-host");
  info.set_sample_session_id("session");
  info.set_sample_sequence(7);
  const auto enqueued_at =
      std::chrono::steady_clock::now() - std::chrono::milliseconds(2);
  assert(queue.Push(info, enqueued_at));

  monitor::PendingMonitorSample sample;
  assert(queue.Pop(&sample));
  assert(sample.info.sample_sequence() == 7);
  assert(sample.enqueued_at == enqueued_at);
  assert(monitor::perf::ElapsedUs(sample.enqueued_at) > 0);
  assert(queue.size() == 0);
  assert(queue.bytes() == 0);
}

void TestRemoteHealthFeedbackIsConservativeAndMonotonic() {
  monitor::diagnostics::RemoteHealthFeedback remote(
      std::chrono::seconds(1));
  monitor::proto::MonitorFeedback empty_from_old_server;
  assert(!remote.Accept(empty_from_old_server, "host-a", 100000));

  monitor::proto::MonitorFeedback feedback;
  feedback.set_host_name("host-a");
  feedback.set_health_valid(true);
  feedback.set_node_anomaly_score(0.9);
  feedback.set_result_timestamp_ms(100000);
  feedback.set_result_version(100);
  const auto received =
      monitor::diagnostics::RemoteHealthFeedback::Clock::time_point{};
  assert(!remote.Accept(feedback, "host-b", 100000, received));
  assert(remote.Accept(feedback, "host-a", 100000, received));
  assert(!remote.Accept(feedback, "host-a", 100000, received));

  feedback.set_result_version(101);
  feedback.set_result_timestamp_ms(99000);
  assert(remote.Accept(feedback, "host-a", 100000, received));

  AnomalyResult local;
  local.overall_score = 0.8;
  ObservabilityConfig config;
  auto merged = remote.Merge(local, "host-a", config, received);
  assert(merged.overall_score == 0.9);
  merged = remote.Merge(local, "host-a", config,
                        received + std::chrono::seconds(2));
  assert(merged.overall_score == local.overall_score);

  feedback.set_result_version(100);
  feedback.set_result_timestamp_ms(99999);
  assert(!remote.Accept(feedback, "host-a", 100000, received));

  feedback.set_result_version(101);
  feedback.set_result_timestamp_ms(99999);
  assert(!remote.Accept(feedback, "host-a", 100000, received));

  feedback.set_result_version(102);
  feedback.set_result_timestamp_ms(105001);
  assert(!remote.Accept(feedback, "host-a", 100000, received));

  feedback.set_result_version(103);
  feedback.set_result_timestamp_ms(98000);
  assert(!remote.Accept(feedback, "host-a", 100000, received));
}

}  // namespace

int main() {
  TestAnomalyDetector();
  TestProbeExperimentOptions();
  TestStateMachineTransitions();
  TestRecoveryHysteresis();
  TestProbeController();
  TestAlwaysOnProbeBaseline();
  TestConcurrentExperimentRecords();
  TestProfileSession();
  TestSymbolizerFallback();
  TestProfileStackFrames();
  TestProbeRuntimeStatusProto();
  TestMonitorSendQueuePriority();
  TestMonitorSendQueueQueueWaitUsesSteadyClock();
  TestRemoteHealthFeedbackIsConservativeAndMonotonic();
  return 0;
}
