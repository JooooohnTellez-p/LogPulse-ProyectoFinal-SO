#ifndef LOGPULSE_WORKER_HPP
#define LOGPULSE_WORKER_HPP

#include "types.hpp"

#include <string>

namespace logpulse {

// Runs the single-process concurrent pipeline for one log file in batch mode:
// 1 reader thread (mmap or POSIX read) -> circular BoundedQueue -> N parser threads.
// Blocks via condition variables (no busy-waiting) and uses poison pills for shutdown.
bool run_batch_analysis(const std::string& path,
                        IoMode io_mode,
                        int num_parsers,
                        Metrics& out_metrics,
                        IoStats& out_stats);

}  // namespace logpulse

#endif  // LOGPULSE_WORKER_HPP
