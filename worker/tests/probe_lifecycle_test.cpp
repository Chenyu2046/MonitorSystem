#include "diagnostics/probe_controller.h"
#include "diagnostics/detail/probe_cpu_list.h"
#include "diagnostics/detail/probe_snapshot_math.h"
#include "diagnostics/detail/probe_snapshot_rank.h"
#include "diagnostics/detail/probe_percpu_scratch.h"
#include "diagnostics/detail/probe_map_schema.h"

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <type_traits>
#include <string>

using namespace monitor::diagnostics;
using State = ObservabilityState;
using Clock = ProfileSession::Clock;
using namespace std::chrono_literals;

namespace {

#define REQUIRE(condition)                                                 \
  do {                                                                     \
    if (!(condition)) {                                                    \
      std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << " "             \
                << #condition << '\n';                                     \
      std::exit(1);                                                        \
    }                                                                      \
  } while (false)

constexpr std::size_t Index(ProbeKind kind) {
  return static_cast<std::size_t>(kind);
}

struct Calls {
  std::array<int, 5> attach{};
  std::array<int, 5> detach{};
  std::array<int, 5> read{};
  std::array<int, 5> attach_error{};
  std::array<int, 5> read_error{};
  std::array<bool, 5> attached{};
  bool can_attach = true;
  std::string directory;
  int sample_hz = 0;
};

class FakeBackend : public ProbeController::Backend {
 public:
  explicit FakeBackend(std::shared_ptr<Calls> calls) : calls_(std::move(calls)) {}
  bool CanAttach() const noexcept override { return calls_->can_attach; }

  int Attach(ProbeKind kind, const std::string& directory, int sample_hz) override {
    const auto i = Index(kind);
    REQUIRE(!calls_->attached[i]);
    calls_->directory = directory;
    calls_->sample_hz = sample_hz;
    ++calls_->attach[i];
    const int error = calls_->attach_error[i];
    calls_->attached[i] = error == 0;
    return error;
  }

  void Detach(ProbeKind kind) noexcept override {
    const auto i = Index(kind);
    REQUIRE(calls_->attached[i]);
    ++calls_->detach[i];
    calls_->attached[i] = false;
  }

  int Read(ProbeKind kind, DiagnosticSnapshot* snapshot) override {
    const auto i = Index(kind);
    REQUIRE(calls_->attached[i]);
    ++calls_->read[i];
    // Populate before returning error to emulate partial backend results.
    switch (kind) {
      case ProbeKind::kTcp:
        snapshot->tcp.push_back({42, 41, 7});
        break;
      case ProbeKind::kBlockIo:
        snapshot->block_io.push_back({2, 1, 1, 100, 70});
        break;
      case ProbeKind::kScheduler:
        snapshot->scheduler.push_back({43, 4, 3});
        break;
      case ProbeKind::kOnCpuProfile:
        snapshot->profiling.on_cpu.emplace_back();
        break;
      case ProbeKind::kOffCpuProfile:
        snapshot->profiling.off_cpu.emplace_back();
        break;
    }
    return calls_->read_error[i];
  }

 private:
  std::shared_ptr<Calls> calls_;
};

void TestRetainDesiredProbes() {
  const auto t = Clock::time_point{} + 100s;
  auto calls = std::make_shared<Calls>();
  {
    ProbeController c("/lab/objects", 23, 30, DiagnosticProbeMode::kAdaptive,
                      true, false, std::make_unique<FakeBackend>(calls));
    REQUIRE(c.Apply(State::kNormal, ProfileType::kOnCpu, t));
    REQUIRE(c.DesiredProbes().empty());
    REQUIRE(c.ApplyCount() == 1);
    REQUIRE(c.Apply(State::kSuspect, ProfileType::kOnCpu, t + 1s));
    REQUIRE(calls->attach[Index(ProbeKind::kTcp)] == 1);
    REQUIRE(calls->attach[Index(ProbeKind::kBlockIo)] == 1);
    REQUIRE(calls->directory == "/lab/objects" && calls->sample_hz == 23);
    REQUIRE(c.Apply(State::kDiagnostic, ProfileType::kOnCpu, t + 2s));
    REQUIRE(calls->attach[Index(ProbeKind::kScheduler)] == 1);
    REQUIRE(calls->attach[Index(ProbeKind::kTcp)] == 1);
    REQUIRE(calls->attach[Index(ProbeKind::kBlockIo)] == 1);
    REQUIRE(c.Apply(State::kCooldown, ProfileType::kOnCpu, t + 3s));
    REQUIRE(c.ApplyCount() == 3);  // cooldown keeps the same desired set.
    REQUIRE(c.Apply(State::kSuspect, ProfileType::kOnCpu, t + 4s));
    REQUIRE(calls->detach[Index(ProbeKind::kScheduler)] == 1);
    REQUIRE(calls->detach[Index(ProbeKind::kTcp)] == 0);
    REQUIRE(calls->detach[Index(ProbeKind::kBlockIo)] == 0);
    REQUIRE(c.Apply(State::kNormal, ProfileType::kOnCpu, t + 5s));
    REQUIRE(c.DesiredProbes().empty());
  }
  REQUIRE(calls->attach == calls->detach);
}

void TestPerProbeBackoff() {
  const auto t = Clock::time_point{} + 100s;
  auto calls = std::make_shared<Calls>();
  calls->attach_error[Index(ProbeKind::kTcp)] = -ENOENT;
  ProbeController c({}, 49, 30, DiagnosticProbeMode::kAdaptive, false, false,
                    std::make_unique<FakeBackend>(calls));

  REQUIRE(!c.Apply(State::kSuspect, ProfileType::kOnCpu, t));
  auto status = c.Status(ProbeKind::kTcp);
  REQUIRE(status.requested && !status.attached && !status.available);
  REQUIRE(status.last_error == -ENOENT && status.retry_count == 1);
  REQUIRE(status.next_retry_at == t + 5s);
  REQUIRE(!c.Apply(State::kDiagnostic, ProfileType::kOnCpu, t + 1s));
  REQUIRE(c.Status(ProbeKind::kTcp).next_retry_at == status.next_retry_at);
  REQUIRE(calls->attach[Index(ProbeKind::kScheduler)] == 1);
  REQUIRE(!c.Apply(State::kSuspect, ProfileType::kOnCpu, t + 4s));
  REQUIRE(calls->attach[Index(ProbeKind::kTcp)] == 1);
  REQUIRE(!c.Apply(State::kSuspect, ProfileType::kOnCpu, t + 5s));
  REQUIRE(c.Status(ProbeKind::kTcp).retry_count == 2);
  REQUIRE(c.Status(ProbeKind::kTcp).next_retry_at == t + 15s);
  REQUIRE(!c.Apply(State::kDiagnostic, ProfileType::kOnCpu, t + 14s));
  REQUIRE(calls->attach[Index(ProbeKind::kTcp)] == 2);
  REQUIRE(!c.Apply(State::kDiagnostic, ProfileType::kOnCpu, t + 15s));
  REQUIRE(c.Status(ProbeKind::kTcp).retry_count == 3);
  REQUIRE(c.Status(ProbeKind::kTcp).next_retry_at == Clock::time_point::max());
  REQUIRE(!c.Apply(State::kSuspect, ProfileType::kOnCpu, t + 60s));
  REQUIRE(calls->attach[Index(ProbeKind::kTcp)] == 3);
  REQUIRE(calls->attach[Index(ProbeKind::kBlockIo)] == 1);

  REQUIRE(c.Apply(State::kNormal, ProfileType::kOnCpu, t + 61s));
  REQUIRE(!c.Status(ProbeKind::kTcp).requested);
  REQUIRE(c.Status(ProbeKind::kTcp).retry_count == 0);
  calls->attach_error[Index(ProbeKind::kTcp)] = 0;
  REQUIRE(c.Apply(State::kSuspect, ProfileType::kOnCpu, t + 62s));
  REQUIRE(calls->attach[Index(ProbeKind::kTcp)] == 4);
  REQUIRE(c.Status(ProbeKind::kTcp).attached);
  REQUIRE(c.Status(ProbeKind::kTcp).retry_count == 0);
}

void TestProfileLifecycleAndReset() {
  const auto t = Clock::time_point{} + 100s;
  auto calls = std::make_shared<Calls>();
  {
    ProbeController c({}, 49, 5, DiagnosticProbeMode::kAdaptive, true, false,
                      std::make_unique<FakeBackend>(calls));
    REQUIRE(c.Apply(State::kProfiling, ProfileType::kOnCpu, t));
    REQUIRE(c.Status(ProbeKind::kOnCpuProfile).attached);
    REQUIRE(c.Apply(State::kProfiling, ProfileType::kOnCpu, t + 1s));
    REQUIRE(calls->attach[Index(ProbeKind::kOnCpuProfile)] == 1);
    REQUIRE(c.Apply(State::kProfiling, ProfileType::kOffCpu, t + 2s));
    REQUIRE(calls->detach[Index(ProbeKind::kOnCpuProfile)] == 1);
    REQUIRE(calls->attach[Index(ProbeKind::kOffCpuProfile)] == 1);
    REQUIRE(calls->attach[Index(ProbeKind::kTcp)] == 1);
    REQUIRE(c.Apply(State::kProfiling, ProfileType::kOffCpu, t + 6s));
    REQUIRE(c.Status(ProbeKind::kOffCpuProfile).attached);
    REQUIRE(c.Apply(State::kProfiling, ProfileType::kOffCpu, t + 7s));
    REQUIRE(!c.Status(ProbeKind::kOffCpuProfile).requested);
    REQUIRE(calls->detach[Index(ProbeKind::kOffCpuProfile)] == 1);
    REQUIRE(c.Apply(State::kProfiling, ProfileType::kOnCpu, t + 10s));
    REQUIRE(!c.Status(ProbeKind::kOnCpuProfile).requested);
    REQUIRE(calls->attach[Index(ProbeKind::kOnCpuProfile)] == 1);
    REQUIRE(calls->attach[Index(ProbeKind::kTcp)] == 1);
    REQUIRE(c.Apply(State::kCooldown, ProfileType::kOffCpu, t + 11s));
    REQUIRE(c.Apply(State::kProfiling, ProfileType::kOnCpu, t + 12s));
    REQUIRE(calls->attach[Index(ProbeKind::kOnCpuProfile)] == 2);
    REQUIRE(c.Status(ProbeKind::kOnCpuProfile).attached);

    const auto count = c.ApplyCount();
    c.Reset();
    REQUIRE(c.DesiredProbes().empty());
    for (auto active : calls->attached) REQUIRE(!active);
    REQUIRE(c.ApplyCount() == count);
    REQUIRE(calls->attach == calls->detach);
    const auto detach = calls->detach;
    c.Reset();
    REQUIRE(calls->detach == detach);
    REQUIRE(c.Apply(State::kNormal, ProfileType::kOnCpu, t + 13s));
    REQUIRE(c.ApplyCount() == count + 1);
    REQUIRE(c.Apply(State::kProfiling, ProfileType::kOffCpu, t + 14s));
    REQUIRE(c.Status(ProbeKind::kOffCpuProfile).attached);
  }
  REQUIRE(calls->attach == calls->detach);  // destructor closes active session.
}

void TestAlwaysOnAndStackGate() {
  const auto t = Clock::time_point{} + 100s;
  auto calls = std::make_shared<Calls>();
  ProbeController c({}, 49, 5, DiagnosticProbeMode::kAlwaysOn, false, false,
                    std::make_unique<FakeBackend>(calls));
  REQUIRE(c.Apply(State::kNormal, ProfileType::kOnCpu, t));
  REQUIRE(c.DesiredProbes().size() == 3);
  for (const auto kind : {ProbeKind::kTcp, ProbeKind::kBlockIo,
                          ProbeKind::kScheduler}) {
    REQUIRE(c.Status(kind).attached);
  }
  for (auto state : {State::kSuspect, State::kDiagnostic, State::kCooldown,
                      State::kProfiling, State::kNormal}) {
    REQUIRE(c.Apply(state, ProfileType::kOffCpu, t + 10s));
    REQUIRE(c.DesiredProbes().size() == 3);
    REQUIRE(c.ApplyCount() == 1);
  }
  REQUIRE(calls->attach == (std::array<int, 5>{1, 1, 1, 0, 0}));
  REQUIRE(calls->detach == (std::array<int, 5>{}));
}

void TestSnapshotFailureAtomicity() {
  const auto t = Clock::time_point{} + 100s;
  auto calls = std::make_shared<Calls>();
  ProbeController c({}, 49, 5, DiagnosticProbeMode::kAdaptive, true, false,
                    std::make_unique<FakeBackend>(calls));
  DiagnosticSnapshot snapshot;
  REQUIRE(!c.CollectSnapshot(nullptr));
  REQUIRE(c.Apply(State::kDiagnostic, ProfileType::kOnCpu, t));
  REQUIRE(c.CollectSnapshot(&snapshot));
  REQUIRE(snapshot.tcp_available && snapshot.tcp.size() == 1);
  REQUIRE(snapshot.block_io_available && snapshot.block_io.size() == 1);
  REQUIRE(snapshot.scheduler_available && snapshot.scheduler.size() == 1);
  REQUIRE(snapshot.tcp[0].retransmissions == 7);
  REQUIRE(c.Status(ProbeKind::kTcp).snapshot_ok);

  calls->read_error[Index(ProbeKind::kTcp)] = -EIO;
  REQUIRE(!c.CollectSnapshot(&snapshot));
  REQUIRE(snapshot.tcp_available && snapshot.tcp.empty());
  REQUIRE(snapshot.block_io.size() == 1 && snapshot.scheduler.size() == 1);
  REQUIRE(c.Status(ProbeKind::kTcp).attached);
  REQUIRE(!c.Status(ProbeKind::kTcp).snapshot_ok);
  REQUIRE(c.Status(ProbeKind::kTcp).last_error == 0);
  REQUIRE(c.Status(ProbeKind::kTcp).snapshot_error == -EIO);

  calls->read_error[Index(ProbeKind::kTcp)] = 0;
  REQUIRE(c.CollectSnapshot(&snapshot));
  REQUIRE(snapshot.tcp.size() == 1);
  REQUIRE(c.Status(ProbeKind::kTcp).snapshot_ok);
  REQUIRE(c.Status(ProbeKind::kTcp).snapshot_error == 0);
  REQUIRE(calls->attach[Index(ProbeKind::kTcp)] == 1);

  REQUIRE(c.Apply(State::kNormal, ProfileType::kOnCpu, t + 1s));
  REQUIRE(c.CollectSnapshot(&snapshot));
  REQUIRE(!snapshot.tcp_available && snapshot.tcp.empty());
  REQUIRE(!snapshot.block_io_available && snapshot.block_io.empty());
  REQUIRE(!snapshot.scheduler_available && snapshot.scheduler.empty());
  REQUIRE(c.Status(ProbeKind::kTcp).snapshot_ok);
  REQUIRE(c.Status(ProbeKind::kTcp).snapshot_error == 0);
}

void TestUnavailableBackend() {
  const auto t = Clock::time_point{} + 100s;
  auto calls = std::make_shared<Calls>();
  calls->can_attach = false;
  ProbeController c({}, 49, 5, DiagnosticProbeMode::kAdaptive, true, false,
                    std::make_unique<FakeBackend>(calls));
  DiagnosticSnapshot snapshot;
  REQUIRE(c.Apply(State::kNormal, ProfileType::kOnCpu, t));
  REQUIRE(c.CollectSnapshot(&snapshot));
  REQUIRE(!c.Apply(State::kSuspect, ProfileType::kOnCpu, t + 1s));
  REQUIRE(!c.CollectSnapshot(&snapshot));
  REQUIRE(!c.Status(ProbeKind::kTcp).snapshot_ok);
  REQUIRE(c.Status(ProbeKind::kTcp).snapshot_error == -ENOTSUP);
  REQUIRE(c.Status(ProbeKind::kTcp).retry_count == 0);
  REQUIRE(!c.Status(ProbeKind::kTcp).available && !snapshot.tcp_available);
  REQUIRE(c.Status(ProbeKind::kScheduler).snapshot_ok);
  REQUIRE(!c.Apply(State::kSuspect, ProfileType::kOnCpu, t + 10s));
  REQUIRE(c.ApplyCount() == 2);
  REQUIRE(calls->attach == (std::array<int, 5>{}));
  REQUIRE(calls->read == (std::array<int, 5>{}));
  REQUIRE(c.Apply(State::kNormal, ProfileType::kOnCpu, t + 11s));
  REQUIRE(c.CollectSnapshot(&snapshot));
  REQUIRE(c.Status(ProbeKind::kTcp).snapshot_ok);
  REQUIRE(c.Status(ProbeKind::kTcp).snapshot_error == 0);
}

void TestLifecycleLogClockAndOrdering() {
  const auto t = Clock::time_point{} + 100s;
  auto calls = std::make_shared<Calls>();
  std::ostringstream output;
  auto* saved = std::cout.rdbuf(output.rdbuf());
  {
    ProbeController c({}, 49, 5, DiagnosticProbeMode::kAdaptive, false, true,
                      std::make_unique<FakeBackend>(calls));
    REQUIRE(c.Apply(State::kSuspect, ProfileType::kOnCpu, t));
    REQUIRE(c.Apply(State::kDiagnostic, ProfileType::kOnCpu, t + 1s));
    c.Reset();
  }
  std::cout.rdbuf(saved);
  std::istringstream input(output.str());
  std::string line;
  std::uint64_t last = 0;
  const char* expected[] = {"probe=TCP event=attached",
                            "probe=BLOCK_IO event=attached",
                            "probe=SCHEDULER event=attached",
                            "probe=TCP event=detached",
                            "probe=BLOCK_IO event=detached",
                            "probe=SCHEDULER event=detached"};
  std::size_t n = 0;
  while (std::getline(input, line)) {
    REQUIRE(n < std::size(expected));
    REQUIRE(line.find("[KernScopeProbe] timestamp_ms=") == 0);
    REQUIRE(line.find("mode=adaptive") != std::string::npos);
    REQUIRE(line.find(expected[n++]) != std::string::npos);
    REQUIRE(line.find("error=0") != std::string::npos);
    const auto pos = line.find("monotonic_ns=");
    REQUIRE(pos != std::string::npos);
    const auto now = std::stoull(line.substr(pos + 13));
    REQUIRE(now >= last);
    last = now;
  }
  REQUIRE(n == std::size(expected));
}

void TestRetryRecoveryWithoutPolicyChange() {
  const auto t = Clock::time_point{} + 100s;
  auto calls = std::make_shared<Calls>();
  calls->attach_error[Index(ProbeKind::kTcp)] = -EAGAIN;
  ProbeController c({}, 49, 5, DiagnosticProbeMode::kAdaptive, true, false,
                    std::make_unique<FakeBackend>(calls));
  REQUIRE(!c.Apply(State::kSuspect, ProfileType::kOnCpu, t));
  DiagnosticSnapshot snapshot;
  REQUIRE(!c.CollectSnapshot(&snapshot));
  REQUIRE(snapshot.tcp.empty() && snapshot.block_io.size() == 1);
  calls->attach_error[Index(ProbeKind::kTcp)] = 0;
  REQUIRE(!c.Apply(State::kSuspect, ProfileType::kOnCpu, t + 4999ms));
  REQUIRE(c.Apply(State::kSuspect, ProfileType::kOnCpu, t + 5s));
  REQUIRE(c.Status(ProbeKind::kTcp).attached);
  REQUIRE(c.Status(ProbeKind::kTcp).retry_count == 0);
  REQUIRE(c.Status(ProbeKind::kTcp).last_error == 0);
  REQUIRE(c.Status(ProbeKind::kTcp).next_retry_at == Clock::time_point::min());
  REQUIRE(!c.Status(ProbeKind::kTcp).snapshot_ok);  // pending first read
  REQUIRE(calls->attach[Index(ProbeKind::kBlockIo)] == 1);
  REQUIRE(c.CollectSnapshot(&snapshot));
  REQUIRE(snapshot.tcp.size() == 1);
}

void TestNativeMissingObjects() {
  const auto t = Clock::time_point{} + 100s;
  // Failing before program load does not require BPF capabilities.
  // Never create the directory; verify failure precondition explicitly.
  const std::string absent = "/kernscope-tests-intentionally-absent-probe-objects";
  REQUIRE(!std::filesystem::exists(absent));
  ProbeController c(absent);
  REQUIRE(c.Apply(State::kNormal, ProfileType::kOnCpu, t));
  REQUIRE(!c.Apply(State::kSuspect, ProfileType::kOnCpu, t + 1s));
  const auto& status = c.Status(ProbeKind::kTcp);
  REQUIRE(status.requested && !status.available && !status.attached);
#ifdef ENABLE_EBPF
  REQUIRE(status.last_error == -ENOENT);
  REQUIRE(status.retry_count == 1);
#else
  REQUIRE(status.last_error == -ENOTSUP);
  REQUIRE(status.retry_count == 0);
#endif
  DiagnosticSnapshot snapshot;
  REQUIRE(!c.CollectSnapshot(&snapshot));
  REQUIRE(!status.snapshot_ok && status.snapshot_error == status.last_error);
  c.Reset();
  REQUIRE(!status.requested && !status.attached && status.last_error == 0);
}

void TestOnlineCpuList() {
  using monitor::diagnostics::detail::ParseOnlineCpuList;
  std::vector<int> cpus{99};
  REQUIRE(ParseOnlineCpuList("0-2,6,8-9", 6, &cpus) == 0);
  REQUIRE(cpus == (std::vector<int>{0, 1, 2, 6, 8, 9}));
  REQUIRE(ParseOnlineCpuList("7", 1, &cpus) == 0);
  REQUIRE(cpus == (std::vector<int>{7}));
  // Sparse and very large CPU IDs are different from CPU counts.
  REQUIRE(ParseOnlineCpuList("0,2147483647", 2, &cpus) == 0);
  REQUIRE(cpus == (std::vector<int>{0, 2147483647}));

  const auto saved = cpus;
  for (const auto malformed : {"", "-1", "+1", "2-1", "0,", ",0", "0,,2",
                               "1-2,2-3", "2,1", "1-",
                               "2147483648", "0-1:2", "0, 1"}) {
    REQUIRE(ParseOnlineCpuList(malformed, 100, &cpus) == -EINVAL);
    REQUIRE(cpus == saved);
  }
  REQUIRE(ParseOnlineCpuList("0-2147483647", 100, &cpus) == -E2BIG);
  REQUIRE(cpus == saved);
  REQUIRE(ParseOnlineCpuList("0", 0, &cpus) == -EINVAL);
  REQUIRE(ParseOnlineCpuList("0", 1, nullptr) == -EINVAL);
}

void TestStatusReadOnlyAndInvalidKind() {
  static_assert(std::is_same<decltype(std::declval<ProbeController&>().Status(
                                  ProbeKind::kTcp)),
                             const ProbeController::ProbeStatus&>::value,
                "external code must not alter native attachment ownership");
  ProbeController c;
  bool rejected = false;
  try {
    (void)c.Status(static_cast<ProbeKind>(-1));
  } catch (const std::out_of_range&) {
    rejected = true;
  }
  REQUIRE(rejected);
  REQUIRE(!c.Status(ProbeKind::kTcp).requested);
}

struct BrokenLogBuffer : std::streambuf {
  std::streamsize xsputn(const char*, std::streamsize) override {
    throw std::runtime_error("injected experiment output failure");
  }
  int overflow(int) override {
    throw std::runtime_error("injected experiment output failure");
  }
};

void TestLoggingFailureDoesNotBreakOwnership() {
  const auto t = Clock::time_point{} + 100s;
  auto calls = std::make_shared<Calls>();
  BrokenLogBuffer broken_buffer;
  const auto original_exceptions = std::cout.exceptions();
  auto* original_buffer = std::cout.rdbuf(&broken_buffer);
  std::cout.exceptions(std::ios::badbit | std::ios::failbit);
  {
    ProbeController c({}, 49, 5, DiagnosticProbeMode::kAdaptive, false, true,
                      std::make_unique<FakeBackend>(calls));
    REQUIRE(c.Apply(State::kDiagnostic, ProfileType::kOnCpu, t));
    REQUIRE(c.Status(ProbeKind::kTcp).attached);
    REQUIRE(c.ApplyCount() == 1);
    REQUIRE(c.Apply(State::kDiagnostic, ProfileType::kOnCpu, t + 1s));
    REQUIRE(calls->attach[Index(ProbeKind::kTcp)] == 1);
    c.Reset();
    REQUIRE(c.DesiredProbes().empty());
    REQUIRE(calls->attach == calls->detach);
  }
  std::cout.exceptions(std::ios::goodbit);
  std::cout.rdbuf(original_buffer);
  std::cout.clear();
  std::cout.exceptions(original_exceptions);
}

void TestCounterOverflowIsNotTelemetry() {
  using monitor::diagnostics::detail::CheckedCounterAdd;
  constexpr auto max = std::numeric_limits<std::uint64_t>::max();
  std::uint64_t total = 0;
  REQUIRE(CheckedCounterAdd(max - 1, &total));
  REQUIRE(CheckedCounterAdd(1, &total));
  REQUIRE(total == max);
  REQUIRE(CheckedCounterAdd(0, &total));
  REQUIRE(!CheckedCounterAdd(1, &total));
  REQUIRE(total == max);
  total = 3;
  REQUIRE(!CheckedCounterAdd(max - 2, &total));
  REQUIRE(total == 3);
  REQUIRE(CheckedCounterAdd(max - 3, &total));
  REQUIRE(total == max);

  // On an overflow in one requested probe, the controller must publish
  // none of that probe's staged data while retaining other successful reads.
  auto calls = std::make_shared<Calls>();
  ProbeController c({}, 49, 5, DiagnosticProbeMode::kAdaptive, false, false,
                    std::make_unique<FakeBackend>(calls));
  REQUIRE(c.Apply(State::kDiagnostic));
  calls->read_error[Index(ProbeKind::kBlockIo)] = -EOVERFLOW;
  DiagnosticSnapshot snapshot;
  REQUIRE(!c.CollectSnapshot(&snapshot));
  REQUIRE(snapshot.block_io.empty() && snapshot.block_io_available);
  REQUIRE(snapshot.tcp.size() == 1 && snapshot.scheduler.size() == 1);
  REQUIRE(c.Status(ProbeKind::kBlockIo).snapshot_error == -EOVERFLOW);
}

void TestBlockCounterPlausibility() {
  using monitor::diagnostics::detail::PlausibleBlockCounters;
  constexpr auto max = std::numeric_limits<std::uint64_t>::max();
  REQUIRE(PlausibleBlockCounters(0, 0, 0, 0, 0));
  REQUIRE(PlausibleBlockCounters(2, 1, 1, 100, 70));
  REQUIRE(PlausibleBlockCounters(4, 1, 2, 200, 50));
  REQUIRE(PlausibleBlockCounters(3, 0, 0, 0, 0));
  REQUIRE(PlausibleBlockCounters(max, max - 1, 1, max, max));
  REQUIRE(!PlausibleBlockCounters(0, 0, 0, 1, 1));
  REQUIRE(!PlausibleBlockCounters(1, 1, 1, 10, 10));
  REQUIRE(!PlausibleBlockCounters(max, max, 1, max, 1));
  REQUIRE(!PlausibleBlockCounters(2, 0, 0, 10, 11));
  REQUIRE(!PlausibleBlockCounters(2, 0, 0, 1, 0));
  REQUIRE(!PlausibleBlockCounters(3, 1, 1, 151, 50));
  // High values must not overflow an intermediate count*max product.
  REQUIRE(PlausibleBlockCounters(max, 0, 0, max, max));
}

void TestSchedulerRankingNoWrapAndStableTop() {
  using monitor::diagnostics::detail::KeepTopDiagnostics;
  using monitor::diagnostics::detail::SchedulerRanksBefore;
  constexpr auto max = std::numeric_limits<std::uint64_t>::max();
  std::vector<SchedulerDiagnosticSample> values{
      {3, 8, 2}, {4, max, 1}, {2, 3, 7}, {1, max, 2}};
  // Exact sums above UINT64_MAX must rank before ordinary sums.
  KeepTopDiagnostics(&values, SchedulerRanksBefore, 3);
  REQUIRE(values.size() == 3);
  REQUIRE(values[0].pid == 1 && values[1].pid == 4 &&
          values[2].pid == 2);
  std::vector<SchedulerDiagnosticSample> ties;
  for (std::uint32_t id = 40; id > 0; --id) ties.push_back({id, 10, 1});
  auto reverse = ties;
  std::reverse(reverse.begin(), reverse.end());
  KeepTopDiagnostics(&ties, SchedulerRanksBefore);
  KeepTopDiagnostics(&reverse, SchedulerRanksBefore);
  REQUIRE(ties.size() == 20 && reverse.size() == 20);
  for (std::size_t i = 0; i < ties.size(); ++i) {
    REQUIRE(ties[i].pid == i + 1);
    REQUIRE(reverse[i].pid == ties[i].pid);
  }
  KeepTopDiagnostics(&ties, SchedulerRanksBefore, 0);
  REQUIRE(ties.empty());
}

void TestBoundedProfileStackMaterialization() {
  using monitor::diagnostics::detail::MaterializeProfileTop;
  using monitor::diagnostics::detail::OnCpuRanksBefore;
  using monitor::diagnostics::detail::OffCpuRanksBefore;
  std::vector<OnCpuProfileSample> on_cpu;
  for (std::uint32_t id = 40; id > 0; --id) {
    OnCpuProfileSample sample;
    sample.tgid = id;
    sample.pid = id;
    sample.samples = 10;
    on_cpu.push_back(sample);
  }
  auto reverse = on_cpu;
  std::reverse(reverse.begin(), reverse.end());
  int reads = 0;
  const auto materialize_on = [&](OnCpuProfileSample& sample) {
    ++reads;
    sample.kernel_stack.push_back(sample.pid);
    return 0;
  };
  REQUIRE(MaterializeProfileTop(&on_cpu, OnCpuRanksBefore, materialize_on) == 0);
  REQUIRE(reads == 20 && on_cpu.size() == 20);
  reads = 0;
  REQUIRE(MaterializeProfileTop(&reverse, OnCpuRanksBefore, materialize_on) == 0);
  REQUIRE(reads == 20 && reverse.size() == 20);
  for (std::size_t i = 0; i < on_cpu.size(); ++i) {
    REQUIRE(on_cpu[i].pid == i + 1);
    REQUIRE(reverse[i].pid == on_cpu[i].pid);
    REQUIRE(reverse[i].kernel_stack == on_cpu[i].kernel_stack);
  }
  std::vector<OffCpuProfileSample> off_cpu;
  for (std::uint32_t id = 40; id > 0; --id) {
    OffCpuProfileSample sample;
    sample.pid = id;
    sample.total_duration_ns = 3 * id;
    sample.samples = 100 - id;
    off_cpu.push_back(sample);
  }
  reads = 0;
  REQUIRE(MaterializeProfileTop(
              &off_cpu, OffCpuRanksBefore,
              [&](OffCpuProfileSample& sample) {
                ++reads;
                REQUIRE(sample.pid == static_cast<std::uint32_t>(41 - reads));
                return reads == 3 ? -ENOENT : 0;
              }) == -ENOENT);
  REQUIRE(reads == 3 && off_cpu.size() == 20);
}

void TestPerCpuScratchBounds() {
  using namespace monitor::diagnostics::detail;
  REQUIRE(ValidatePerCpuScratch(1, 8) == 0);
  REQUIRE(ValidatePerCpuScratch(0, 8) == -EINVAL);
  REQUIRE(ValidatePerCpuScratch(-ENOENT, 8) == -ENOENT);
  REQUIRE(ValidatePerCpuScratch(1, 7) == -EINVAL);
  REQUIRE(ValidatePerCpuScratch(1, 0) == -EINVAL);
  REQUIRE(ValidatePerCpuScratch(static_cast<int>(kMaxProbeCpuSlots), 8) == 0);
  REQUIRE(ValidatePerCpuScratch(static_cast<int>(kMaxProbeCpuSlots) + 1, 8) == -E2BIG);
  REQUIRE(ValidatePerCpuScratch(1, kMaxProbeScratchBytes) == 0);
  REQUIRE(ValidatePerCpuScratch(2, kMaxProbeScratchBytes) == -E2BIG);
  REQUIRE(ValidatePerCpuScratch(1, std::numeric_limits<std::size_t>::max() - 7) == -E2BIG);

  std::vector<std::uint64_t> slots{42};
  REQUIRE(AllocatePerCpuScratch(4, &slots) == 0);
  REQUIRE(slots.size() == 4);
  REQUIRE(AllocatePerCpuScratch(std::numeric_limits<int>::max(), &slots) == -E2BIG);
  REQUIRE(slots.size() == 4);  // never allocate a truncated, undersized buffer
  REQUIRE(AllocatePerCpuScratch<std::uint64_t>(1, nullptr) == -EINVAL);
}

void TestMapSchemaFailClosed() {
  using namespace monitor::diagnostics::detail;
  const ProbeMapSchema expected{7, 16, 8, 4096};
  REQUIRE(ValidateProbeMapSchema(expected, expected) == 0);
  REQUIRE(ValidateProbeMapSchema(expected, {7, 16, 8, 2048}) == 0);
  REQUIRE(ValidateProbeMapSchema(expected, {8, 16, 8, 4096}) == -EPROTO);
  REQUIRE(ValidateProbeMapSchema(expected, {7, 8, 8, 4096}) == -EPROTO);
  REQUIRE(ValidateProbeMapSchema(expected, {7, 16, 4, 4096}) == -EPROTO);
  REQUIRE(ValidateProbeMapSchema(expected, {7, 16, 8, 0}) == -E2BIG);
  REQUIRE(ValidateProbeMapSchema(expected, {7, 16, 8, 4097}) == -E2BIG);
  REQUIRE(SameProbeMapSchema(expected, expected));
  REQUIRE(!SameProbeMapSchema(expected, {7, 16, 8, 4095}));
  REQUIRE(!SameProbeMapSchema(expected, {7, 16, 12, 4096}));
}

void TestProfileStackIdBounds() {
  using monitor::diagnostics::detail::ValidProfileStackId;
  REQUIRE(ValidProfileStackId(-EFAULT, 16384));
  REQUIRE(ValidProfileStackId(0, 16384));
  REQUIRE(ValidProfileStackId(16383, 16384));
  REQUIRE(!ValidProfileStackId(16384, 16384));
  REQUIRE(!ValidProfileStackId(0, 0));
  REQUIRE(!ValidProfileStackId(-EFAULT, 0));
  // The kernel rounds a non-power-of-two stack map size to bucket count.
  REQUIRE(ValidProfileStackId(7, 5));
  REQUIRE(!ValidProfileStackId(8, 5));
  REQUIRE(ValidProfileStackId(std::numeric_limits<std::int32_t>::max(),
                              std::uint32_t{1} << 31));
  REQUIRE(!ValidProfileStackId(0, std::numeric_limits<std::uint32_t>::max()));
}

void TestRetryDeadlineSaturates() {
  auto calls = std::make_shared<Calls>();
  calls->attach_error[Index(ProbeKind::kTcp)] = -EAGAIN;
  ProbeController c({}, 49, 5, DiagnosticProbeMode::kAdaptive, false, false,
                    std::make_unique<FakeBackend>(calls));
  const auto latest = Clock::time_point::max();
  REQUIRE(!c.Apply(State::kSuspect, ProfileType::kOnCpu, latest - 2s));
  REQUIRE(c.Status(ProbeKind::kTcp).retry_count == 1);
  REQUIRE(c.Status(ProbeKind::kTcp).next_retry_at == latest);
  REQUIRE(!c.Apply(State::kDiagnostic, ProfileType::kOnCpu, latest - 1s));
  REQUIRE(calls->attach[Index(ProbeKind::kTcp)] == 1);
  REQUIRE(!c.Apply(State::kDiagnostic, ProfileType::kOnCpu, latest));
  REQUIRE(calls->attach[Index(ProbeKind::kTcp)] == 1);
  REQUIRE(c.Apply(State::kNormal, ProfileType::kOnCpu, latest));
  REQUIRE(c.Status(ProbeKind::kTcp).retry_count == 0);
  REQUIRE(c.Status(ProbeKind::kTcp).next_retry_at == Clock::time_point::min());
}

}  // namespace

int main() {
  TestRetainDesiredProbes();
  TestPerProbeBackoff();
  TestProfileLifecycleAndReset();
  TestAlwaysOnAndStackGate();
  TestSnapshotFailureAtomicity();
  TestUnavailableBackend();
  TestLifecycleLogClockAndOrdering();
  TestRetryRecoveryWithoutPolicyChange();
  TestNativeMissingObjects();
  TestOnlineCpuList();
  TestStatusReadOnlyAndInvalidKind();
  TestLoggingFailureDoesNotBreakOwnership();
  TestCounterOverflowIsNotTelemetry();
  TestBlockCounterPlausibility();
  TestSchedulerRankingNoWrapAndStableTop();
  TestBoundedProfileStackMaterialization();
  TestPerCpuScratchBounds();
  TestMapSchemaFailClosed();
  TestProfileStackIdBounds();
  TestRetryDeadlineSaturates();
  std::cout << "PASS deterministic probe reconciliation and native error-path tests (no live kernel measurements)\n";
}
