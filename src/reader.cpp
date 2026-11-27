#include "reader.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace logpulse {

namespace {

bool parse_proc_kb_line(const char* buf, const char* key, long& out_kb) {
    const char* found = std::strstr(buf, key);
    if (!found) {
        return false;
    }
    const char* p = found + std::strlen(key);
    while (*p == ' ' || *p == '\t') {
        ++p;
    }
    char* end = nullptr;
    long val = std::strtol(p, &end, 10);
    if (end == p) {
        return false;
    }
    out_kb = val;
    return true;
}

void push_lines_from_range(const char* begin,
                           const char* end,
                           const std::shared_ptr<std::string>& owned_buf,
                           BoundedQueue& queue,
                           size_t batch_lines) {
    LineBatch batch;
    batch.owned_buf = owned_buf;
    batch.lines.reserve(batch_lines);

    const char* cur = begin;
    while (cur < end) {
        const size_t remaining = static_cast<size_t>(end - cur);
        const void* nl_ptr = std::memchr(cur, '\n', remaining);
        const char* line_end = nl_ptr ? static_cast<const char*>(nl_ptr) : end;

        batch.lines.emplace_back(cur, static_cast<size_t>(line_end - cur));
        if (batch.lines.size() >= batch_lines) {
            queue.push(std::move(batch));
            batch = LineBatch{};
            batch.owned_buf = owned_buf;
            batch.lines.reserve(batch_lines);
        }

        cur = nl_ptr ? (line_end + 1) : end;
    }

    if (!batch.lines.empty()) {
        queue.push(std::move(batch));
    }
}

}  // namespace

bool read_proc_memory_kb(long& vmrss_kb, long& vmhwm_kb) {
    vmrss_kb = 0;
    vmhwm_kb = 0;

    int fd = ::open("/proc/self/status", O_RDONLY);
    if (fd < 0) {
        return false;
    }

    char buf[8192];
    size_t total = 0;
    while (total + 1 < sizeof(buf)) {
        ssize_t n = ::read(fd, buf + total, sizeof(buf) - 1 - total);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            ::close(fd);
            return false;
        }
        if (n == 0) {
            break;
        }
        total += static_cast<size_t>(n);
    }
    ::close(fd);
    buf[total] = '\0';

    bool ok_rss = parse_proc_kb_line(buf, "VmRSS:", vmrss_kb);
    bool ok_hwm = parse_proc_kb_line(buf, "VmHWM:", vmhwm_kb);
    return ok_rss || ok_hwm;
}

bool capture_rusage(struct rusage& out) {
    if (::getrusage(RUSAGE_SELF, &out) != 0) {
        std::perror("getrusage");
        return false;
    }
    return true;
}

MmapFile::~MmapFile() {
    close_unmap();
}

MmapFile::MmapFile(MmapFile&& other) noexcept
    : fd_(other.fd_), data_(other.data_), size_(other.size_) {
    other.fd_ = -1;
    other.data_ = nullptr;
    other.size_ = 0;
}

MmapFile& MmapFile::operator=(MmapFile&& other) noexcept {
    if (this != &other) {
        close_unmap();
        fd_ = other.fd_;
        data_ = other.data_;
        size_ = other.size_;
        other.fd_ = -1;
        other.data_ = nullptr;
        other.size_ = 0;
    }
    return *this;
}

bool MmapFile::open_and_map(const std::string& path) {
    close_unmap();

    fd_ = ::open(path.c_str(), O_RDONLY);
    if (fd_ < 0) {
        std::perror(("open(" + path + ")").c_str());
        return false;
    }

    struct stat st {};
    if (::fstat(fd_, &st) != 0) {
        std::perror(("fstat(" + path + ")").c_str());
        close_unmap();
        return false;
    }

    if (!S_ISREG(st.st_mode)) {
        std::fprintf(stderr, "Error: '%s' no es un archivo regular.\n", path.c_str());
        close_unmap();
        return false;
    }

    if (st.st_size < 0) {
        std::fprintf(stderr, "Error: tamano negativo en '%s'.\n", path.c_str());
        close_unmap();
        return false;
    }

    size_ = static_cast<size_t>(st.st_size);
    if (size_ == 0) {
        // Empty file: keep fd open as valid open state, skip mmap(len=0) which returns EINVAL.
        data_ = nullptr;
        return true;
    }

    void* mapped = ::mmap(nullptr, size_, PROT_READ, MAP_PRIVATE, fd_, 0);
    if (mapped == MAP_FAILED) {
        std::perror(("mmap(" + path + ")").c_str());
        close_unmap();
        return false;
    }

    data_ = static_cast<char*>(mapped);
    (void)::madvise(data_, size_, MADV_SEQUENTIAL);
    return true;
}

void MmapFile::close_unmap() {
    if (data_ != nullptr && size_ > 0) {
        ::munmap(data_, size_);
    }
    data_ = nullptr;
    size_ = 0;
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

bool produce_batches_mmap(const MmapFile& mapped,
                          BoundedQueue& queue,
                          size_t batch_lines,
                          int num_parsers) {
    if (!mapped.is_open()) {
        queue.push_poison_pills(num_parsers);
        return false;
    }
    if (mapped.size() > 0 && mapped.data() != nullptr) {
        push_lines_from_range(mapped.data(),
                              mapped.data() + mapped.size(),
                              nullptr,
                              queue,
                              batch_lines);
    }
    queue.push_poison_pills(num_parsers);
    return true;
}

static bool produce_batches_from_fd(int fd,
                                    BoundedQueue& queue,
                                    size_t batch_lines,
                                    const std::string& label) {
    constexpr size_t kReadBufSize = 256U * 1024U;
    std::vector<char> buf(kReadBufSize);
    std::string carry;
    bool read_ok = true;

    while (true) {
        ssize_t nread = ::read(fd, buf.data(), buf.size());
        if (nread < 0) {
            if (errno == EINTR) {
                continue;
            }
            std::perror(("read(" + label + ")").c_str());
            read_ok = false;
            break;
        }
        if (nread == 0) {
            break;
        }

        const size_t n = static_cast<size_t>(nread);
        const void* last_nl_ptr = nullptr;
        for (size_t i = n; i > 0; --i) {
            if (buf[i - 1] == '\n') {
                last_nl_ptr = &buf[i - 1];
                break;
            }
        }

        if (!last_nl_ptr) {
            carry.append(buf.data(), n);
            continue;
        }

        const size_t prefix_len =
            static_cast<size_t>(static_cast<const char*>(last_nl_ptr) - buf.data()) + 1;

        auto owned = std::make_shared<std::string>();
        owned->reserve(carry.size() + prefix_len);
        owned->append(carry);
        owned->append(buf.data(), prefix_len);

        carry.assign(buf.data() + prefix_len, n - prefix_len);

        push_lines_from_range(owned->data(),
                              owned->data() + owned->size(),
                              owned,
                              queue,
                              batch_lines);
    }

    if (read_ok && !carry.empty()) {
        auto owned = std::make_shared<std::string>(std::move(carry));
        LineBatch tail_batch;
        tail_batch.owned_buf = owned;
        tail_batch.lines.emplace_back(owned->data(), owned->size());
        queue.push(std::move(tail_batch));
    }

    return read_ok;
}

bool produce_batches_read(const std::string& path,
                          BoundedQueue& queue,
                          size_t batch_lines,
                          int num_parsers,
                          size_t& out_file_bytes) {
    out_file_bytes = 0;

    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) {
        std::perror(("open(" + path + ")").c_str());
        queue.push_poison_pills(num_parsers);
        return false;
    }

    struct stat st {};
    if (::fstat(fd, &st) == 0 && st.st_size > 0) {
        out_file_bytes = static_cast<size_t>(st.st_size);
    }

    const bool read_ok = produce_batches_from_fd(fd, queue, batch_lines, path);

    ::close(fd);
    queue.push_poison_pills(num_parsers);
    return read_ok;
}

bool has_gz_extension(const std::string& path) {
    return path.size() >= 3 && path.compare(path.size() - 3, 3, ".gz") == 0;
}

bool produce_batches_gzip(const std::string& path,
                          BoundedQueue& queue,
                          size_t batch_lines,
                          int num_parsers,
                          size_t& out_file_bytes) {
    out_file_bytes = 0;

    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) {
        std::perror(("stat(" + path + ")").c_str());
        queue.push_poison_pills(num_parsers);
        return false;
    }
    if (!S_ISREG(st.st_mode)) {
        std::fprintf(stderr, "Error: '%s' no es un archivo regular.\n", path.c_str());
        queue.push_poison_pills(num_parsers);
        return false;
    }
    if (st.st_size > 0) {
        out_file_bytes = static_cast<size_t>(st.st_size);
    }

    int pfd[2] = {-1, -1};
    if (::pipe(pfd) != 0) {
        std::perror("pipe(zcat)");
        queue.push_poison_pills(num_parsers);
        return false;
    }

    std::fflush(nullptr);
    pid_t zpid = ::fork();
    if (zpid < 0) {
        std::perror("fork(zcat)");
        ::close(pfd[0]);
        ::close(pfd[1]);
        queue.push_poison_pills(num_parsers);
        return false;
    }

    if (zpid == 0) {
        ::close(pfd[0]);
        if (::dup2(pfd[1], STDOUT_FILENO) < 0) {
            ::_exit(127);
        }
        ::close(pfd[1]);
        ::execlp("zcat", "zcat", path.c_str(), static_cast<char*>(nullptr));
        ::_exit(127);
    }

    ::close(pfd[1]);
    const bool read_ok = produce_batches_from_fd(pfd[0], queue, batch_lines, path);
    ::close(pfd[0]);

    int wstatus = 0;
    pid_t r = -1;
    do {
        r = ::waitpid(zpid, &wstatus, 0);
    } while (r < 0 && errno == EINTR);

    const bool child_ok = (r == zpid) && WIFEXITED(wstatus) && (WEXITSTATUS(wstatus) == 0);
    if (!child_ok) {
        std::fprintf(stderr, "Error: zcat fallo al descomprimir '%s'.\n", path.c_str());
    }

    queue.push_poison_pills(num_parsers);
    return read_ok && child_ok;
}

}  // namespace logpulse
