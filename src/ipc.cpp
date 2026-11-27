#include "ipc.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace logpulse {

namespace {

bool sem_wait_retry(sem_t* sem) {
    while (::sem_wait(sem) != 0) {
        if (errno == EINTR) {
            continue;
        }
        std::perror("sem_wait");
        return false;
    }
    return true;
}

}  // namespace

SharedMemorySegment::~SharedMemorySegment() {
    cleanup();
}

bool SharedMemorySegment::create(const std::string& name, uint32_t num_workers) {
    cleanup();

    if (num_workers == 0 || num_workers > kMaxWorkers) {
        std::fprintf(stderr, "Error: num_workers (%u) fuera de rango [1..%zu].\n",
                     num_workers, kMaxWorkers);
        return false;
    }

    int fd = ::shm_open(name.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0) {
        std::perror(("shm_open(" + name + ")").c_str());
        return false;
    }

    const size_t total_bytes = sizeof(ShmRegion);
    if (::ftruncate(fd, static_cast<off_t>(total_bytes)) != 0) {
        std::perror("ftruncate");
        ::close(fd);
        ::shm_unlink(name.c_str());
        return false;
    }

    void* ptr = ::mmap(nullptr, total_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (ptr == MAP_FAILED) {
        std::perror("mmap(shm)");
        ::close(fd);
        ::shm_unlink(name.c_str());
        return false;
    }

    std::memset(ptr, 0, total_bytes);
    auto* reg = static_cast<ShmRegion*>(ptr);
    reg->num_workers = num_workers;

    name_ = name;
    fd_ = fd;
    region_ = reg;
    mapped_bytes_ = total_bytes;
    owner_pid_ = ::getpid();
    sem_initialized_count_ = 0;

    for (uint32_t i = 0; i < num_workers; ++i) {
        if (::sem_init(&region_->slots[i].sem, 1, 1) != 0) {
            std::perror("sem_init");
            cleanup();
            return false;
        }
        region_->slots[i].worker_index = i;
        ++sem_initialized_count_;
    }

    return true;
}

bool SharedMemorySegment::publish_snapshot(uint32_t idx,
                                           pid_t worker_pid,
                                           const ShmMetricsSnapshot& snap,
                                           WorkerState state,
                                           uint64_t last_inode,
                                           uint64_t last_offset) {
    if (!region_ || idx >= region_->num_workers) {
        return false;
    }
    ShmWorkerSlot& slot = region_->slots[idx];
    if (!sem_wait_retry(&slot.sem)) {
        return false;
    }
    slot.worker_pid = worker_pid;
    slot.worker_index = idx;
    slot.worker_state = static_cast<uint32_t>(state);
    slot.last_inode = last_inode;
    slot.last_offset = last_offset;
    slot.snapshot = snap;
    slot.valid = 1;
    if (::sem_post(&slot.sem) != 0) {
        std::perror("sem_post");
        return false;
    }
    return true;
}

bool SharedMemorySegment::reset_slot(uint32_t idx, WorkerState state) {
    if (!region_ || idx >= region_->num_workers) {
        return false;
    }
    ShmWorkerSlot& slot = region_->slots[idx];
    if (!sem_wait_retry(&slot.sem)) {
        return false;
    }
    slot.worker_pid = 0;
    slot.valid = 0;
    slot.worker_index = idx;
    slot.worker_state = static_cast<uint32_t>(state);
    slot.last_inode = 0;
    slot.last_offset = 0;
    std::memset(&slot.snapshot, 0, sizeof(slot.snapshot));
    if (::sem_post(&slot.sem) != 0) {
        std::perror("sem_post");
        return false;
    }
    return true;
}

bool SharedMemorySegment::read_snapshot(uint32_t idx, ShmWorkerSlot& out) {
    if (!region_ || idx >= region_->num_workers) {
        return false;
    }
    ShmWorkerSlot& slot = region_->slots[idx];
    if (!sem_wait_retry(&slot.sem)) {
        return false;
    }
    out.worker_pid = slot.worker_pid;
    out.valid = slot.valid;
    out.worker_index = slot.worker_index;
    out.worker_state = slot.worker_state;
    out.last_inode = slot.last_inode;
    out.last_offset = slot.last_offset;
    out.snapshot = slot.snapshot;
    if (::sem_post(&slot.sem) != 0) {
        std::perror("sem_post");
        return false;
    }
    return true;
}

void SharedMemorySegment::cleanup() {
    const bool is_owner = (owner_pid_ > 0 && ::getpid() == owner_pid_);

    if (region_ != nullptr && mapped_bytes_ > 0) {
        if (is_owner) {
            for (uint32_t i = 0; i < sem_initialized_count_; ++i) {
                ::sem_destroy(&region_->slots[i].sem);
            }
        }
        ::munmap(region_, mapped_bytes_);
    }
    region_ = nullptr;
    mapped_bytes_ = 0;
    sem_initialized_count_ = 0;

    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }

    if (is_owner && !name_.empty()) {
        ::shm_unlink(name_.c_str());
    }
    name_.clear();
    owner_pid_ = -1;
}

bool write_status_msg(int fd, const StatusMessage& msg) {
    const auto* data = reinterpret_cast<const char*>(&msg);
    size_t offset = 0;
    while (offset < sizeof(StatusMessage)) {
        ssize_t n = ::write(fd, data + offset, sizeof(StatusMessage) - offset);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            std::perror("write(status_pipe)");
            return false;
        }
        offset += static_cast<size_t>(n);
    }
    return true;
}

bool read_status_msg(int fd, StatusMessage& out) {
    auto* data = reinterpret_cast<char*>(&out);
    size_t offset = 0;
    while (offset < sizeof(StatusMessage)) {
        ssize_t n = ::read(fd, data + offset, sizeof(StatusMessage) - offset);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            std::perror("read(status_pipe)");
            return false;
        }
        if (n == 0) {
            return false;
        }
        offset += static_cast<size_t>(n);
    }
    return true;
}

}  // namespace logpulse
