#ifndef LOGPULSE_METRICS_HPP
#define LOGPULSE_METRICS_HPP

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

}  // namespace logpulse

#endif  // LOGPULSE_METRICS_HPP
