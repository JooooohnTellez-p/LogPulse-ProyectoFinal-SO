#include "live_watcher.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <memory>
#include <poll.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace logpulse {

namespace {

void drain_inotify_events(int inotify_fd) {
    alignas(struct inotify_event) char buf[4096];
    while (true) {
        ssize_t n = ::read(inotify_fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (n == 0) {
            break;
        }
    }
}

void push_owned_lines(const std::shared_ptr<std::string>& owned,
                      BoundedQueue& queue,
                      size_t batch_lines) {
    if (!owned || owned->empty()) {
        return;
    }
    const char* cur = owned->data();
    const char* end = cur + owned->size();

    LineBatch batch;
    batch.owned_buf = owned;
    batch.lines.reserve(batch_lines);

    while (cur < end) {
        const size_t remaining = static_cast<size_t>(end - cur);
        const void* nl_ptr = std::memchr(cur, '\n', remaining);
        const char* line_end = nl_ptr ? static_cast<const char*>(nl_ptr) : end;

        batch.lines.emplace_back(cur, static_cast<size_t>(line_end - cur));
        if (batch.lines.size() >= batch_lines) {
            queue.push(std::move(batch));
            batch = LineBatch{};
            batch.owned_buf = owned;
            batch.lines.reserve(batch_lines);
        }

        cur = nl_ptr ? (line_end + 1) : end;
    }

    if (!batch.lines.empty()) {
        queue.push(std::move(batch));
    }
}

}  // namespace

LiveFileWatcher::~LiveFileWatcher() {
    close_all();
}

bool LiveFileWatcher::init(const std::string& file_path,
                           uint64_t resume_inode,
                           uint64_t resume_offset) {
    close_all();

    file_path_ = file_path;
    std::filesystem::path p(file_path_);
    std::filesystem::path parent = p.parent_path();
    dir_path_ = parent.empty() ? std::string(".") : parent.string();

    std::error_code ec;
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
    }

    inotify_fd_ = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (inotify_fd_ < 0) {
        std::perror("inotify_init1");
        return false;
    }

    const uint32_t mask = IN_MODIFY | IN_CLOSE_WRITE | IN_MOVED_FROM |
                          IN_MOVED_TO | IN_CREATE | IN_DELETE | IN_ATTRIB;
    watch_wd_ = ::inotify_add_watch(inotify_fd_, dir_path_.c_str(), mask);
    if (watch_wd_ < 0) {
        std::perror(("inotify_add_watch(" + dir_path_ + ")").c_str());
        close_all();
        return false;
    }

    return open_initial(resume_inode, resume_offset);
}

bool LiveFileWatcher::open_initial(uint64_t resume_inode, uint64_t resume_offset) {
    struct stat st {};
    if (::stat(file_path_.c_str(), &st) != 0) {
        if (errno == ENOENT) {
            fd_ = -1;
            return true;
        }
        std::perror(("stat(" + file_path_ + ")").c_str());
        return false;
    }
    if (!S_ISREG(st.st_mode)) {
        std::fprintf(stderr, "Error: '%s' no es un archivo regular.\n", file_path_.c_str());
        return false;
    }
    if (resume_inode != 0) {
        if (!try_open_new_inode(false)) {
            return false;
        }
        if (static_cast<uint64_t>(cur_ino_) == resume_inode) {
            const uint64_t clamped = std::min<uint64_t>(resume_offset, max_seen_stat_size_);
            off_t seeked = ::lseek(fd_, static_cast<off_t>(clamped), SEEK_SET);
            if (seeked >= 0) {
                offset_ = static_cast<size_t>(seeked);
            }
        }
        return true;
    }
    return try_open_new_inode(true);
}

bool LiveFileWatcher::try_open_new_inode(bool seek_end) {
    int new_fd = ::open(file_path_.c_str(), O_RDONLY | O_CLOEXEC);
    if (new_fd < 0) {
        return false;
    }

    struct stat st {};
    if (::fstat(new_fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(new_fd);
        return false;
    }

    off_t pos = 0;
    if (seek_end) {
        pos = ::lseek(new_fd, 0, SEEK_END);
        if (pos < 0) {
            pos = 0;
        }
    }

    if (fd_ >= 0) {
        ::close(fd_);
    }
    fd_ = new_fd;
    cur_dev_ = st.st_dev;
    cur_ino_ = st.st_ino;
    offset_ = static_cast<size_t>(pos);
    max_seen_stat_size_ = static_cast<size_t>(st.st_size > 0 ? st.st_size : 0);
    carry_.clear();
    return true;
}

void LiveFileWatcher::flush_carry(BoundedQueue& queue) {
    if (carry_.empty()) {
        return;
    }
    auto owned = std::make_shared<std::string>(std::move(carry_));
    carry_.clear();
    LineBatch batch;
    batch.owned_buf = owned;
    batch.lines.emplace_back(owned->data(), owned->size());
    queue.push(std::move(batch));
}

void LiveFileWatcher::drain_fd(BoundedQueue& queue, size_t batch_lines) {
    if (fd_ < 0) {
        return;
    }

    constexpr size_t kChunkSize = 64U * 1024U;
    std::vector<char> buf(kChunkSize);

    while (true) {
        ssize_t nread = ::read(fd_, buf.data(), buf.size());
        if (nread < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (nread == 0) {
            break;
        }

        const size_t n = static_cast<size_t>(nread);
        offset_ += n;

        const char* last_nl = nullptr;
        for (size_t i = n; i > 0; --i) {
            if (buf[i - 1] == '\n') {
                last_nl = &buf[i - 1];
                break;
            }
        }

        if (!last_nl) {
            carry_.append(buf.data(), n);
            continue;
        }

        const size_t prefix_len = static_cast<size_t>(last_nl - buf.data()) + 1;
        auto owned = std::make_shared<std::string>();
        owned->reserve(carry_.size() + prefix_len);
        owned->append(carry_);
        owned->append(buf.data(), prefix_len);

        carry_.assign(buf.data() + prefix_len, n - prefix_len);
        push_owned_lines(owned, queue, batch_lines);
    }
}

void LiveFileWatcher::check_and_sync(BoundedQueue& queue,
                                     size_t batch_lines,
                                     const std::function<void(uint64_t)>& on_rotate) {
    struct stat path_st {};
    const bool path_exists = (::stat(file_path_.c_str(), &path_st) == 0 && S_ISREG(path_st.st_mode));

    if (fd_ >= 0 && path_exists &&
        (path_st.st_ino != cur_ino_ || path_st.st_dev != cur_dev_)) {
        // Rotation detected: drain remaining bytes on the old inode before switching
        drain_fd(queue, batch_lines);
        flush_carry(queue);

        if (try_open_new_inode(false)) {
            ++rotations_;
            if (on_rotate) {
                on_rotate(rotations_);
            }
            drain_fd(queue, batch_lines);
        }
        return;
    }

    if (fd_ >= 0) {
        struct stat fd_st {};
        if (::fstat(fd_, &fd_st) == 0 && fd_st.st_size >= 0) {
            const size_t reported = static_cast<size_t>(fd_st.st_size);
            if (reported > max_seen_stat_size_) {
                max_seen_stat_size_ = reported;
            } else if (reported < max_seen_stat_size_ && reported < offset_) {
                // Only rewind when reported fstat size genuinely shrinks (in-place truncation)
                ::lseek(fd_, 0, SEEK_SET);
                offset_ = 0;
                max_seen_stat_size_ = reported;
                carry_.clear();
            }
        }
        drain_fd(queue, batch_lines);
        return;
    }

    if (path_exists && try_open_new_inode(false)) {
        drain_fd(queue, batch_lines);
    }
}

bool LiveFileWatcher::run_loop(BoundedQueue& queue,
                               size_t batch_lines,
                               int num_parsers,
                               int stop_fd,
                               const std::function<void(uint64_t)>& on_rotate,
                               const std::function<void(uint64_t, uint64_t)>& on_progress) {
    if (inotify_fd_ < 0) {
        queue.push_poison_pills(num_parsers);
        return false;
    }

    uint64_t last_rep_ino = 0;
    uint64_t last_rep_off = 0;
    auto emit_progress = [&]() {
        if (!on_progress || fd_ < 0) {
            return;
        }
        const uint64_t ino_u64 = static_cast<uint64_t>(cur_ino_);
        const uint64_t off_u64 = static_cast<uint64_t>(offset_);
        if (ino_u64 != last_rep_ino || off_u64 != last_rep_off) {
            last_rep_ino = ino_u64;
            last_rep_off = off_u64;
            on_progress(ino_u64, off_u64);
        }
    };

    // Check once right at start in case file appeared between init() and run_loop()
    check_and_sync(queue, batch_lines, on_rotate);
    emit_progress();

    while (true) {
        struct pollfd pfds[2]{};
        pfds[0].fd = inotify_fd_;
        pfds[0].events = POLLIN;
        pfds[1].fd = stop_fd;
        pfds[1].events = POLLIN;
        nfds_t nfds = (stop_fd >= 0) ? 2 : 1;

        int pr = ::poll(pfds, nfds, 100);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            std::perror("poll(live_watcher)");
            break;
        }

        if (pfds[0].revents & POLLIN) {
            drain_inotify_events(inotify_fd_);
        }

        check_and_sync(queue, batch_lines, on_rotate);
        emit_progress();

        if (nfds == 2 && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
            // Final sync before orderly shutdown
            check_and_sync(queue, batch_lines, on_rotate);
            emit_progress();
            break;
        }
    }

    queue.push_poison_pills(num_parsers);
    return true;
}

void LiveFileWatcher::close_all() {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
    if (inotify_fd_ >= 0) {
        if (watch_wd_ >= 0) {
            ::inotify_rm_watch(inotify_fd_, watch_wd_);
        }
        ::close(inotify_fd_);
        inotify_fd_ = -1;
    }
    watch_wd_ = -1;
    cur_dev_ = 0;
    cur_ino_ = 0;
    offset_ = 0;
    max_seen_stat_size_ = 0;
    carry_.clear();
}

}  // namespace logpulse
