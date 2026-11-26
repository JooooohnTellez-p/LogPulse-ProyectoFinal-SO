#ifndef LOGPULSE_COORDINATOR_HPP
#define LOGPULSE_COORDINATOR_HPP

#include "types.hpp"

#include <string>
#include <vector>

namespace logpulse {

// Forks one worker process per input file in batch mode, collects status events over a POSIX pipe,
// aggregates per-worker metrics from POSIX shared memory (protected by pshared=1 semaphores),
// and reaps all child processes cleanly via waitpid().
bool run_multiprocess_batch(const std::vector<std::string>& files,
                            IoMode io_mode,
                            int num_parsers,
                            Metrics& out_metrics,
                            IoStats& out_stats,
                            bool& out_is_child,
                            int& out_child_exit);

// Forks one live-mode worker process per input file (inotify + rotation + SHM publisher),
// monitors SIGINT/SIGTERM/SIGCHLD and worker status via poll(), prints 1 Hz status updates,
// detects dead workers (e.g. kill -9), and performs clean shutdown on signal or duration_sec.
bool run_live_coordinator(const std::vector<std::string>& files,
                          int num_parsers,
                          int duration_sec,
                          Metrics& out_metrics,
                          IoStats& out_stats,
                          bool& out_is_child,
                          int& out_child_exit);

}  // namespace logpulse

#endif  // LOGPULSE_COORDINATOR_HPP
