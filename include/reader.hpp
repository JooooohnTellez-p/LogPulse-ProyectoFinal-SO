#ifndef LOGPULSE_READER_HPP
#define LOGPULSE_READER_HPP

#include "bounded_queue.hpp"
#include "types.hpp"

#include <cstddef>
#include <string>
#include <sys/resource.h>

namespace logpulse {

// Reads VmRSS and VmHWM (in KB) from /proc/self/status.
bool read_proc_memory_kb(long& vmrss_kb, long& vmhwm_kb);

// Captures current process resource usage via getrusage(RUSAGE_SELF).
bool capture_rusage(struct rusage& out);

// RAII wrapper for read-only file mapping with mmap() + madvise().
class MmapFile {
public:
    MmapFile() = default;
    ~MmapFile();

    MmapFile(const MmapFile&) = delete;
    MmapFile& operator=(const MmapFile&) = delete;

    MmapFile(MmapFile&& other) noexcept;
    MmapFile& operator=(MmapFile&& other) noexcept;

    bool open_and_map(const std::string& path);
    void close_unmap();

    const char* data() const noexcept { return data_; }
    size_t size() const noexcept { return size_; }
    bool is_open() const noexcept { return fd_ >= 0; }

private:
    int fd_ = -1;
    char* data_ = nullptr;
    size_t size_ = 0;
};

// Scans mapped file memory into LineBatch items and terminates parsers with poison pills.
bool produce_batches_mmap(const MmapFile& mapped,
                          BoundedQueue& queue,
                          size_t batch_lines,
                          int num_parsers);

// Reads file using POSIX read() with a 256 KiB buffer, handles line carry across chunks,
// and terminates parsers with poison pills.
bool produce_batches_read(const std::string& path,
                          BoundedQueue& queue,
                          size_t batch_lines,
                          int num_parsers,
                          size_t& out_file_bytes);

// Returns true if path ends with ".gz".
bool has_gz_extension(const std::string& path);

// Reads a .gz log file by spawning zcat via fork() + dup2() + execlp() over a pipe.
bool produce_batches_gzip(const std::string& path,
                          BoundedQueue& queue,
                          size_t batch_lines,
                          int num_parsers,
                          size_t& out_file_bytes);

}  // namespace logpulse

#endif  // LOGPULSE_READER_HPP
