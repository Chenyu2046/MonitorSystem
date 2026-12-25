// Privileged Linux integration test; only run on a disposable test VM.
#include "diagnostics/probe_controller.h"

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>

using namespace monitor::diagnostics;

void Require(bool ok, std::string_view description) {
  if (!ok) {
    std::cerr << "FAIL " << description << '\n';
    std::exit(1);
  }
}

bool Saw(std::string_view log, std::string_view kind, std::string_view event) {
  const std::string needle = "probe=" + std::string(kind) + " event=" +
                             std::string(event) + " ";
  return log.find(needle) != std::string_view::npos;
}

int main(int argc, char** argv) {
  if (argc != 3) return 2;
  const bool old = std::string_view(argv[2]) == "baseline";
  Require(old || std::string_view(argv[2]) == "fixed", "explicit revision");
  using State = ObservabilityState;
  using Clock = ProfileSession::Clock;
  using namespace std::chrono_literals;
  const auto t = Clock::now();
  std::ostringstream events;
  const auto render = [&events](const char* phase) {
    const auto s = events.str();
    events.str({});
    events.clear();
    std::cerr << "[" << phase << "]\n" << s;
    return s;
  };
  auto* saved = std::cout.rdbuf(events.rdbuf());
  {
    ProbeController c(argv[1], 49, 10, DiagnosticProbeMode::kAdaptive, true, true);
    Require(c.Apply(State::kNormal, ProfileType::kOnCpu, t), "normal no probe");
    Require(c.Apply(State::kSuspect, ProfileType::kOnCpu, t + 1s), "TCP/block attach");
    auto s = render("normal_to_suspect");
    Require(Saw(s, "TCP", "attached") && Saw(s, "BLOCK_IO", "attached")
           && !Saw(s, "SCHEDULER", "attached"), "two specific links");
    DiagnosticSnapshot snapshot;
    Require(c.CollectSnapshot(&snapshot) && snapshot.tcp_available &&
            snapshot.block_io_available && !snapshot.scheduler_available,
            "suspect map access");
    Require(c.Apply(State::kDiagnostic, ProfileType::kOnCpu, t + 2s),
            "scheduler attach");
    s = render("suspect_to_diagnostic");
    Require(Saw(s, "SCHEDULER", "attached"), "only newly desired scheduler");
    for (const auto* p : {"TCP", "BLOCK_IO"}) {
      Require(Saw(s, p, "detached") == old && Saw(s, p, "attached") == old,
              "demonstrate baseline churn / no fixed churn");
    }
    Require(c.CollectSnapshot(&snapshot) && snapshot.tcp_available &&
            snapshot.block_io_available && snapshot.scheduler_available,
            "diagnostic map access");
    Require(c.Apply(State::kSuspect, ProfileType::kOnCpu, t + 3s), "narrow policy");
    s = render("diagnostic_to_suspect");
    Require(Saw(s, "SCHEDULER", "detached") &&
            Saw(s, "TCP", "detached") == old &&
            Saw(s, "BLOCK_IO", "detached") == old &&
            !c.Status(ProbeKind::kScheduler).attached,
            "remove precisely scheduler after fix");
    Require(c.Apply(State::kNormal, ProfileType::kOnCpu, t + 4s), "disarm");
    s = render("suspect_to_normal");
    Require(Saw(s, "TCP", "detached") && Saw(s, "BLOCK_IO", "detached") &&
            !c.Status(ProbeKind::kTcp).attached &&
            !c.Status(ProbeKind::kBlockIo).attached, "normal disposes both probes");
  }
  {
    ProbeController failed("/does-not-exist/kernscope", 49, 10,
                           DiagnosticProbeMode::kAdaptive, false, true);
    Require(!failed.Apply(State::kSuspect, ProfileType::kOnCpu, t), "controlled failure");
    const auto first = failed.Status(ProbeKind::kTcp);
    Require(first.retry_count == 1 && first.last_error != 0 &&
            first.next_retry_at > t, "initial backoff");
    render("synthetic_missing_objects_initial");
    Require(!failed.Apply(State::kDiagnostic, ProfileType::kOnCpu, t + 1s),
            "unavailable target expands");
    const auto& second = failed.Status(ProbeKind::kTcp);
    const auto s = render("synthetic_missing_objects_expansion");
    Require(Saw(s, "TCP", "attach_failed") == old, "no backoff bypass after fix");
    if (!old) {
      Require(first.retry_count == second.retry_count &&
              first.next_retry_at == second.next_retry_at &&
              first.last_error == second.last_error, "keep per-probe failure data");
      Require(!failed.Apply(State::kDiagnostic, ProfileType::kOnCpu,
                            first.next_retry_at), "retry fails at deadline");
      Require(failed.Status(ProbeKind::kTcp).retry_count == 2,
              "due retry still proceeds");
    }
    render("synthetic_missing_objects_due_retry");
  }
  if (!old) {
    ProbeController c(argv[1], 49, 10, DiagnosticProbeMode::kAdaptive, true, true);
    // Perf-event access varies by runner. Verify controlled session
    // reconfiguration by exactly which stack hook was attempted/released.
    c.Apply(State::kProfiling, ProfileType::kOnCpu, t);
    auto s = render("profile_on_cpu");
    const bool oncpu = c.Status(ProbeKind::kOnCpuProfile).attached;
    Require(oncpu || Saw(s, "ONCPU", "attach_failed"), "on-CPU session attempted");
    c.Apply(State::kProfiling, ProfileType::kOffCpu, t + 1s);
    s = render("profile_type_change");
    const bool offcpu = c.Status(ProbeKind::kOffCpuProfile).attached;
    Require(!c.Status(ProbeKind::kOnCpuProfile).requested &&
            !c.Status(ProbeKind::kOnCpuProfile).attached &&
            c.Status(ProbeKind::kOffCpuProfile).requested &&
            (offcpu || Saw(s, "OFFCPU", "attach_failed")) &&
            (!oncpu || Saw(s, "ONCPU", "detached")) &&
            !Saw(s, "TCP", "detached") && !Saw(s, "SCHEDULER", "detached"),
            "explicit profile type change, steady diagnostic hooks retained");
    c.Apply(State::kProfiling, ProfileType::kOffCpu, t + 12s);
    s = render("profile_expiration");
    Require(!c.Status(ProbeKind::kOffCpuProfile).requested &&
            !c.Status(ProbeKind::kOffCpuProfile).attached &&
            (!offcpu || Saw(s, "OFFCPU", "detached")) &&
            !Saw(s, "TCP", "detached") && !Saw(s, "SCHEDULER", "detached"),
            "expired stack removed, steady diagnostic hooks retained");
  }
  render("final_controller_cleanup");
  std::cout.rdbuf(saved);
  std::cout << "PASS live probe lifecycle " << argv[2] << '\n';
}
