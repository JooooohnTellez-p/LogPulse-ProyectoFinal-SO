#ifndef LOGPULSE_COORDINATOR_HPP
#define LOGPULSE_COORDINATOR_HPP

#include "types.hpp"

#include <string>
#include <vector>

namespace logpulse {

// Forks one worker process per input file, collects status events over a POSIX pipe,
// aggregates per-worker metrics from POSIX shared memory (protected by pshared=1 semaphores),
// and reaps all child processes cleanly via waitpid().
// If the current process is a forked child, sets out_is_child = true and out_child_exit
// so the caller can return cleanly from main().
bool run_multiprocess_batch(const std::vector<std::string>& files,
                            IoMode io_mode,
                            int num_parsers,
                            Metrics& out_metrics,
                            IoStats& out_stats,
                            bool& out_is_child,
                            int& out_child_exit);

}  // namespace logpulse

#endif  // LOGPULSE_COORDINATOR_HPP
