#include "diagnostics/probe_controller.h"

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <memory>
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

}  // namespace

int main() {
  TestRetainDesiredProbes();
  TestPerProbeBackoff();
  std::cout << "PASS deterministic probe reconciliation tests (fake backend, no kernel measurements)\n";
}
