#ifndef LOGPULSE_WORKER_HPP
#define LOGPULSE_WORKER_HPP

#include "ipc.hpp"
#include "types.hpp"

#include <cstdint>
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

// Runs the live-mode worker pipeline inside a forked worker process:
// 1 reader thread (inotify + rotation) -> BoundedQueue -> N parser threads -> 1 publisher thread (SHM).
bool run_live_worker(const std::string& path,
                     int num_parsers,
                     uint32_t worker_index,
                     SharedMemorySegment& shm,
                     int status_pipe_fd,
                     int stop_fd,
                     uint64_t resume_inode = 0,
                     uint64_t resume_offset = 0);

}  // namespace logpulse

#endif  // LOGPULSE_WORKER_HPP
