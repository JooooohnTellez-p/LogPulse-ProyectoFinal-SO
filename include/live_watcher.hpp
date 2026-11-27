#ifndef LOGPULSE_LIVE_WATCHER_HPP
#define LOGPULSE_LIVE_WATCHER_HPP

#include "bounded_queue.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <sys/types.h>

namespace logpulse {

// Watches a log file in live mode using Linux inotify + fstat() + lseek() + poll().
// Detects inode changes from log rotation without busy-waiting, draining the old
// descriptor before opening the new inode so no lines are lost or duplicated.
class LiveFileWatcher {
public:
    LiveFileWatcher() = default;
    ~LiveFileWatcher();

    LiveFileWatcher(const LiveFileWatcher&) = delete;
    LiveFileWatcher& operator=(const LiveFileWatcher&) = delete;

    bool init(const std::string& file_path,
              uint64_t resume_inode = 0,
              uint64_t resume_offset = 0);
    void close_all();

    bool run_loop(BoundedQueue& queue,
                  size_t batch_lines,
                  int num_parsers,
                  int stop_fd,
                  const std::function<void(uint64_t)>& on_rotate,
                  const std::function<void(uint64_t, uint64_t)>& on_progress = nullptr);

    uint64_t rotations() const noexcept { return rotations_; }

private:
    bool open_initial(uint64_t resume_inode, uint64_t resume_offset);
    bool try_open_new_inode(bool seek_end);
    void drain_fd(BoundedQueue& queue, size_t batch_lines);
    void flush_carry(BoundedQueue& queue);
    void check_and_sync(BoundedQueue& queue,
                        size_t batch_lines,
                        const std::function<void(uint64_t)>& on_rotate);

    std::string file_path_;
    std::string dir_path_;
    int inotify_fd_ = -1;
    int watch_wd_ = -1;
    int fd_ = -1;
    dev_t cur_dev_ = 0;
    ino_t cur_ino_ = 0;
    size_t offset_ = 0;
    size_t max_seen_stat_size_ = 0;
    uint64_t rotations_ = 0;
    std::string carry_;
};

}  // namespace logpulse

#endif  // LOGPULSE_LIVE_WATCHER_HPP
