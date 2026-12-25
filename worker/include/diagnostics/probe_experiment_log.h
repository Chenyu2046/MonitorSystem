#pragma once

#include <iostream>
#include <mutex>
#include <string>

namespace monitor::diagnostics {

// The lifecycle, sample and RPC records come from different translation units
// and threads. Serialize complete experiment records with the same process-wide
// lock. This is used only when the opt-in experiment log is enabled.
inline void WriteProbeExperimentRecord(std::string record) {
  static std::mutex experiment_log_mutex;
  std::lock_guard<std::mutex> lock(experiment_log_mutex);
  record += '\n';
  std::cout << record << std::flush;
}

}  // namespace monitor::diagnostics
