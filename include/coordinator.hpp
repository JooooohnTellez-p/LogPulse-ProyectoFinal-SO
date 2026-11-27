#ifndef LOGPULSE_COORDINATOR_HPP
#define LOGPULSE_COORDINATOR_HPP

#include "types.hpp"

#include <string>
#include <vector>

namespace logpulse {

// Forks one worker process per input file in batch mode, collects status events over a POSIX pipe,
// aggregates per-worker metrics from POSIX shared memory (protected by pshared=1 semaphores),
// optionally renders the interactive ncurses panel, and reaps all child processes via waitpid().
bool run_multiprocess_batch(const std::vector<std::string>& files,
                            IoMode io_mode,
                            int num_parsers,
                            bool use_tui,
                            const std::string& csv_export_path,
                            Metrics& out_metrics,
                            IoStats& out_stats,
                            bool& out_is_child,
                            int& out_child_exit);

// Forks one live-mode worker process per input file (inotify + rotation + SHM publisher),
// monitors SIGINT/SIGTERM/SIGCHLD, stdin (ncurses keys q/p/e), and worker status via poll(),
// detects dead workers (e.g. kill -9) and optionally relaunches them from their last offset.
bool run_live_coordinator(const std::vector<std::string>& files,
                          int num_parsers,
                          int duration_sec,
                          bool use_tui,
                          bool auto_restart,
                          const std::string& csv_export_path,
                          Metrics& out_metrics,
                          IoStats& out_stats,
                          bool& out_is_child,
                          int& out_child_exit);

}  // namespace logpulse

#endif  // LOGPULSE_COORDINATOR_HPP
