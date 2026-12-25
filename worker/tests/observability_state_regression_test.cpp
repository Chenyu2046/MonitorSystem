/**
 * Deterministic, dependency-free state-machine regression cases. The clock
 * is explicitly advanced so sample streaks and dwell boundaries do not depend
 * on machine load or wall-clock timing. Checks remain active in Release.
 */
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <string_view>

#include "diagnostics/observability_state.h"

namespace {
using monitor::diagnostics::AnomalyResult;
using monitor::diagnostics::ObservabilityConfig;
using monitor::diagnostics::ObservabilityState;
using Machine = monitor::diagnostics::ObservabilityStateMachine;
using State = ObservabilityState;
using namespace std::chrono_literals;

void CheckState(const Machine& machine, State expected,
                std::string_view context) {
  if (machine.state() != expected) {
    std::cerr << context << ": expected " << static_cast<int>(expected)
              << ", got " << static_cast<int>(machine.state()) << '\n';
    std::exit(1);
  }
}

AnomalyResult Score(double score, bool profile = false) {
  AnomalyResult result;
  result.overall_score = score;
  result.should_profile = profile;
  return result;
}

void TestRecoveryInterruptsSuspectEscalation() {
  ObservabilityConfig config;
  Machine machine(config);
  const Machine::Clock::time_point start{};

  machine.Update(Score(1.0), start);
  machine.Update(Score(1.0), start + 1s);
  CheckState(machine, State::kSuspect, "suspect entered");

  machine.Update(Score(config.diagnostic_enter_score), start + 2s);
  machine.Update(Score(config.recovery_score), start + 3s);
  machine.Update(Score(config.diagnostic_enter_score), start + 4s);
  CheckState(machine, State::kSuspect,
             "recovery sample interrupts consecutive diagnostic streak");

  machine.Update(Score(config.diagnostic_enter_score), start + 5s);
  CheckState(machine, State::kDiagnostic,
             "two fresh consecutive diagnostic samples escalate");
}
void TestRecoveryInterruptsCooldownEscalation() {
  ObservabilityConfig config;
  config.cooldown_sec = 3;
  Machine machine(config);
  const Machine::Clock::time_point start{};

  for (int sec = 0; sec < 4; ++sec) {
    machine.Update(Score(1.0), start + std::chrono::seconds(sec));
  }
  CheckState(machine, State::kDiagnostic, "diagnostic entered");
  for (int sec = 4; sec <= 6; ++sec) {
    machine.Update(Score(config.recovery_score),
                   start + std::chrono::seconds(sec));
  }
  CheckState(machine, State::kCooldown, "cooldown entered");

  // A sustained high score before the dwell expires must not count.
  machine.Update(Score(1.0), start + 7s);
  machine.Update(Score(1.0), start + 8s);
  machine.Update(Score(1.0), start + 9s);
  CheckState(machine, State::kCooldown, "first post-dwell high sample");

  machine.Update(Score(config.recovery_score), start + 10s);
  machine.Update(Score(1.0), start + 11s);
  CheckState(machine, State::kCooldown,
             "low sample interrupts post-dwell diagnostic streak");
  machine.Update(Score(1.0), start + 12s);
  CheckState(machine, State::kDiagnostic,
             "fresh post-dwell high samples escalate");
}
void TestCooldownDemotesIntermediateAnomaly() {
  ObservabilityConfig config;
  config.cooldown_sec = 3;
  Machine machine(config);
  const Machine::Clock::time_point start{};
  const auto moderate = Score(config.suspect_enter_score);

  for (int sec = 0; sec < 4; ++sec) {
    machine.Update(Score(1.0), start + std::chrono::seconds(sec));
  }
  for (int sec = 4; sec <= 6; ++sec) {
    machine.Update(Score(config.recovery_score),
                   start + std::chrono::seconds(sec));
  }
  CheckState(machine, State::kCooldown, "cooldown entered");

  machine.Update(moderate, start + 7s);
  machine.Update(moderate, start + 8s);
  CheckState(machine, State::kCooldown,
             "moderate score cannot shorten cooldown dwell");
  machine.Update(moderate, start + 9s);
  CheckState(machine, State::kSuspect,
             "intermediate score at dwell deadline releases scheduler probe");

  // Demotion must keep true recovery hysteresis. It is not yet NORMAL.
  machine.Update(Score(config.recovery_score), start + 10s);
  machine.Update(Score(config.recovery_score), start + 11s);
  CheckState(machine, State::kSuspect, "recovery still requires three samples");
  machine.Update(Score(config.recovery_score), start + 12s);
  CheckState(machine, State::kNormal, "recovery after demotion");
}
}  // namespace

int main() {
  TestRecoveryInterruptsSuspectEscalation();
  TestRecoveryInterruptsCooldownEscalation();
  TestCooldownDemotesIntermediateAnomaly();
  std::cout << "observability state regression cases passed\n";
}
