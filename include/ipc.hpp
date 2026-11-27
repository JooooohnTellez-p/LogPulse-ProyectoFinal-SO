#ifndef LOGPULSE_IPC_HPP
#define LOGPULSE_IPC_HPP

#include <cstddef>
#include <cstdint>
#include <semaphore.h>
#include <string>
#include <sys/types.h>

namespace logpulse {

constexpr size_t kMaxTopItems = 10;
constexpr size_t kMaxIpLen = 64;
constexpr size_t kMaxUrlLen = 128;
constexpr size_t kMaxWorkers = 16;

struct ShmTopIp {
    char ip[kMaxIpLen];
    uint64_t count;
};

struct ShmTopUrl {
    char url[kMaxUrlLen];
    uint64_t count;
};

struct ShmTopSlowUrl {
    char url[kMaxUrlLen];
    double avg_time;
    uint64_t count;
};

struct ShmMetricsSnapshot {
    uint64_t total_lines;
    uint64_t valid_requests;
    uint64_t malformed_lines;
    uint64_t lines_without_time;
    uint64_t status_2xx;
    uint64_t status_3xx;
    uint64_t status_4xx;
    uint64_t status_5xx;
    uint64_t status_other;
    uint64_t total_bytes;

    double elapsed_sec;
    long minor_faults;
    long major_faults;
    long vmrss_before_kb;
    long vmrss_after_kb;
    long vmhwm_kb;
    size_t file_bytes;

    uint32_t top_ip_count;
    ShmTopIp top_ips[kMaxTopItems];

    uint32_t top_url_count;
    ShmTopUrl top_urls[kMaxTopItems];

    uint32_t top_slow_count;
    ShmTopSlowUrl top_slow_urls[kMaxTopItems];

    uint64_t rotation_count;
};

enum class WorkerState : uint32_t {
    Starting = 0,
    Running = 1,
    Finished = 2,
    Dead = 3,
    Error = 4
};

struct ShmWorkerSlot {
    sem_t sem;
    pid_t worker_pid;
    uint32_t valid;
    uint32_t worker_index;
    uint32_t worker_state;
    uint64_t last_inode;
    uint64_t last_offset;
    ShmMetricsSnapshot snapshot;
};

struct ShmRegion {
    uint32_t num_workers;
    ShmWorkerSlot slots[kMaxWorkers];
};

// RAII POSIX shared-memory region with per-slot process-shared semaphores (pshared=1).
// Inherited across fork(): only the creator process (owner_pid_) destroys semaphores and unlinks shm.
class SharedMemorySegment {
public:
    SharedMemorySegment() = default;
    ~SharedMemorySegment();

    SharedMemorySegment(const SharedMemorySegment&) = delete;
    SharedMemorySegment& operator=(const SharedMemorySegment&) = delete;

    bool create(const std::string& name, uint32_t num_workers);
    bool publish_snapshot(uint32_t idx,
                          pid_t worker_pid,
                          const ShmMetricsSnapshot& snap,
                          WorkerState state = WorkerState::Running,
                          uint64_t last_inode = 0,
                          uint64_t last_offset = 0);
    bool reset_slot(uint32_t idx, WorkerState state = WorkerState::Starting);
    bool read_snapshot(uint32_t idx, ShmWorkerSlot& out);
    void cleanup();

    const std::string& name() const noexcept { return name_; }
    bool is_open() const noexcept { return region_ != nullptr; }

private:
    std::string name_;
    int fd_ = -1;
    ShmRegion* region_ = nullptr;
    size_t mapped_bytes_ = 0;
    pid_t owner_pid_ = -1;
    uint32_t sem_initialized_count_ = 0;
};

enum class StatusEvent : uint32_t {
    Started = 1,
    Finished = 2,
    Error = 3,
    Rotated = 4,
    Heartbeat = 5
};

struct StatusMessage {
    pid_t pid;
    uint32_t worker_index;
    StatusEvent event;
    int32_t exit_code;
};

bool write_status_msg(int fd, const StatusMessage& msg);
bool read_status_msg(int fd, StatusMessage& out);

}  // namespace logpulse

#endif  // LOGPULSE_IPC_HPP
