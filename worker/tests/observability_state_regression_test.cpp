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
}  // namespace

int main() {
  TestRecoveryInterruptsSuspectEscalation();
  std::cout << "observability state regression cases passed\n";
}
