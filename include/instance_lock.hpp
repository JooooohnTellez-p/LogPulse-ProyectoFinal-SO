#ifndef LOGPULSE_INSTANCE_LOCK_HPP
#define LOGPULSE_INSTANCE_LOCK_HPP

#include <string>
#include <sys/types.h>

namespace logpulse {

// Optional extension: single-instance PID lock file backed by POSIX flock(LOCK_EX | LOCK_NB).
// Safe across fork(): only the creator process (owner_pid_) unlinks and unlocks on release.
class InstanceLock {
public:
    InstanceLock() = default;
    ~InstanceLock();

    InstanceLock(const InstanceLock&) = delete;
    InstanceLock& operator=(const InstanceLock&) = delete;

    bool acquire(const std::string& lock_path, pid_t& out_existing_pid);
    void release();

    bool is_held() const noexcept { return fd_ >= 0; }
    const std::string& path() const noexcept { return path_; }

private:
    int fd_ = -1;
    pid_t owner_pid_ = -1;
    std::string path_;
};

}  // namespace logpulse

#endif  // LOGPULSE_INSTANCE_LOCK_HPP
