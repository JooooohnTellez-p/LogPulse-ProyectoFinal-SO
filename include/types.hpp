#ifndef LOGPULSE_TYPES_HPP
#define LOGPULSE_TYPES_HPP

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace logpulse {

struct LogEntry {
    std::string_view ip;
    std::string_view timestamp;
    std::string_view method;
    std::string_view url;
    int status = 0;
    uint64_t bytes = 0;
    double response_time = 0.0;
    bool has_response_time = false;
};

struct UrlLatency {
    double total_time = 0.0;
    uint64_t count = 0;
};

struct TopIp {
    std::string ip;
    uint64_t count = 0;
};

struct TopUrl {
    std::string url;
    uint64_t count = 0;
};

struct TopSlowUrl {
    std::string url;
    double avg_time = 0.0;
    uint64_t count = 0;
};

struct Metrics {
    uint64_t total_lines = 0;
    uint64_t valid_requests = 0;
    uint64_t malformed_lines = 0;
    uint64_t lines_without_time = 0;
    uint64_t status_2xx = 0;
    uint64_t status_3xx = 0;
    uint64_t status_4xx = 0;
    uint64_t status_5xx = 0;
    uint64_t status_other = 0;
    uint64_t total_bytes = 0;
    std::unordered_map<std::string, uint64_t> ip_counts;
    std::unordered_map<std::string, uint64_t> url_counts;
    std::unordered_map<std::string, UrlLatency> url_latencies;
};

enum class IoMode {
    Mmap,
    Read,
    Compare
};

enum class RunMode {
    Lote,
    Vivo
};

struct IoStats {
    double elapsed_sec = 0.0;
    long minor_faults = 0;
    long major_faults = 0;
    long vmrss_before_kb = 0;
    long vmrss_after_kb = 0;
    long vmhwm_kb = 0;
    size_t file_bytes = 0;
};

struct CliOptions {
    RunMode run_mode = RunMode::Lote;
    IoMode io_mode = IoMode::Mmap;
    int num_threads = 4;
    int duration_sec = 0;
    bool multiprocess = false;
    bool auto_restart = false;
    bool no_tui = false;
    bool no_lock = false;
    std::string lock_path = "/tmp/logpulse.lock";
    std::string csv_path;
    std::vector<std::string> input_files;
};

struct LineBatch {
    // Non-null in read() mode so string_view elements remain valid; null in mmap() mode.
    std::shared_ptr<std::string> owned_buf;
    std::vector<std::string_view> lines;
    bool is_poison = false;
};

}  // namespace logpulse

#endif  // LOGPULSE_TYPES_HPP
