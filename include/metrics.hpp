#ifndef LOGPULSE_METRICS_HPP
#define LOGPULSE_METRICS_HPP

#include "ipc.hpp"
#include "types.hpp"

#include <cstddef>
#include <string>
#include <vector>

namespace logpulse {

void record_entry(Metrics& m, const LogEntry& entry);
void record_malformed(Metrics& m);
void merge_metrics(Metrics& dst, const Metrics& src);

std::vector<TopIp> compute_top_ips(const Metrics& m, size_t limit = 10);
std::vector<TopUrl> compute_top_urls(const Metrics& m, size_t limit = 10);
std::vector<TopSlowUrl> compute_top_slow_urls(const Metrics& m, size_t limit = 10);

void print_metrics_report(const Metrics& m,
                          const IoStats& stats,
                          const std::string& label,
                          int threads);

void print_io_comparison(const Metrics& mmap_metrics,
                         const IoStats& mmap_stats,
                         const Metrics& read_metrics,
                         const IoStats& read_stats,
                         int threads);

bool export_metrics_csv(const std::string& path,
                        const Metrics& m,
                        const IoStats& stats);

void fill_shm_snapshot(const Metrics& m,
                       const IoStats& stats,
                       ShmMetricsSnapshot& out,
                       uint64_t rotation_count = 0);

void merge_shm_snapshot(const ShmMetricsSnapshot& snap,
                        Metrics& dst_metrics,
                        IoStats& dst_stats,
                        bool is_first);

void print_live_status_line(const Metrics& m,
                            const IoStats& stats,
                            uint64_t rotations,
                            int alive_workers,
                            int total_workers);

}  // namespace logpulse

#endif  // LOGPULSE_METRICS_HPP
