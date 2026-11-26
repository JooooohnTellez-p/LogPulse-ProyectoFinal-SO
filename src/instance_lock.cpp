#include "instance_lock.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <sys/file.h>
#include <unistd.h>

namespace logpulse {

namespace {

bool write_all_lock(int fd, const char* data, size_t len) {
    size_t offset = 0;
    while (offset < len) {
        ssize_t n = ::write(fd, data + offset, len - offset);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        offset += static_cast<size_t>(n);
    }
    return true;
}

pid_t read_existing_pid(int fd) {
    if (::lseek(fd, 0, SEEK_SET) < 0) {
        return 0;
    }
    char buf[64];
    ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
    if (n <= 0) {
        return 0;
    }
    buf[n] = '\0';
    char* end = nullptr;
    long v = std::strtol(buf, &end, 10);
    if (end == buf || v <= 0) {
        return 0;
    }
    return static_cast<pid_t>(v);
}

}  // namespace

InstanceLock::~InstanceLock() {
    release();
}

bool InstanceLock::acquire(const std::string& lock_path, pid_t& out_existing_pid) {
    release();
    out_existing_pid = 0;

    std::error_code ec;
    std::filesystem::path p(lock_path);
    if (p.has_parent_path()) {
        std::filesystem::create_directories(p.parent_path(), ec);
    }

    int fd = ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0644);
    if (fd < 0) {
        std::perror(("open(" + lock_path + ")").c_str());
        return false;
    }

    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        if (errno == EWOULDBLOCK || errno == EAGAIN) {
            out_existing_pid = read_existing_pid(fd);
        } else {
            std::perror(("flock(" + lock_path + ")").c_str());
        }
        ::close(fd);
        return false;
    }

    fd_ = fd;
    owner_pid_ = ::getpid();
    path_ = lock_path;

    if (::ftruncate(fd_, 0) == 0 && ::lseek(fd_, 0, SEEK_SET) >= 0) {
        std::string pid_line = std::to_string(owner_pid_) + "\n";
        (void)write_all_lock(fd_, pid_line.data(), pid_line.size());
    }

    return true;
}

void InstanceLock::release() {
    if (fd_ >= 0) {
        const bool is_owner = (owner_pid_ > 0 && ::getpid() == owner_pid_);
        if (is_owner) {
            if (!path_.empty()) {
                ::unlink(path_.c_str());
            }
            ::flock(fd_, LOCK_UN);
        }
        ::close(fd_);
        fd_ = -1;
    }
    owner_pid_ = -1;
    path_.clear();
}

}  // namespace logpulse
