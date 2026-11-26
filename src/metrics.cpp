#include "metrics.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <unistd.h>

namespace logpulse {

namespace {

bool write_all_fd(int fd, const char* data, size_t len) {
    size_t offset = 0;
    while (offset < len) {
        ssize_t n = ::write(fd, data + offset, len - offset);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            std::perror("write");
            return false;
        }
        offset += static_cast<size_t>(n);
    }
    return true;
}

std::string csv_escape(const std::string& field) {
    bool needs_quotes = false;
    for (char c : field) {
        if (c == ',' || c == '"' || c == '\n' || c == '\r') {
            needs_quotes = true;
            break;
        }
    }
    if (!needs_quotes) {
        return field;
    }
    std::string out;
    out.reserve(field.size() + 4);
    out.push_back('"');
    for (char c : field) {
        if (c == '"') {
            out.push_back('"');
        }
        out.push_back(c);
    }
    out.push_back('"');
    return out;
}

}  // namespace

void record_entry(Metrics& m, const LogEntry& entry) {
    ++m.total_lines;
    ++m.valid_requests;
    m.total_bytes += entry.bytes;

    if (entry.status >= 200 && entry.status < 300) {
        ++m.status_2xx;
    } else if (entry.status >= 300 && entry.status < 400) {
        ++m.status_3xx;
    } else if (entry.status >= 400 && entry.status < 500) {
        ++m.status_4xx;
    } else if (entry.status >= 500 && entry.status < 600) {
        ++m.status_5xx;
    } else {
        ++m.status_other;
    }

    ++m.ip_counts[std::string(entry.ip)];
    std::string url_key(entry.url);
    ++m.url_counts[url_key];

    if (entry.has_response_time) {
        UrlLatency& lat = m.url_latencies[url_key];
        lat.total_time += entry.response_time;
        ++lat.count;
    } else {
        ++m.lines_without_time;
    }
}

void record_malformed(Metrics& m) {
    ++m.total_lines;
    ++m.malformed_lines;
}

void merge_metrics(Metrics& dst, const Metrics& src) {
    dst.total_lines += src.total_lines;
    dst.valid_requests += src.valid_requests;
    dst.malformed_lines += src.malformed_lines;
    dst.lines_without_time += src.lines_without_time;
    dst.status_2xx += src.status_2xx;
    dst.status_3xx += src.status_3xx;
    dst.status_4xx += src.status_4xx;
    dst.status_5xx += src.status_5xx;
    dst.status_other += src.status_other;
    dst.total_bytes += src.total_bytes;

    for (const auto& kv : src.ip_counts) {
        dst.ip_counts[kv.first] += kv.second;
    }
    for (const auto& kv : src.url_counts) {
        dst.url_counts[kv.first] += kv.second;
    }
    for (const auto& kv : src.url_latencies) {
        UrlLatency& lat = dst.url_latencies[kv.first];
        lat.total_time += kv.second.total_time;
        lat.count += kv.second.count;
    }
}

std::vector<TopIp> compute_top_ips(const Metrics& m, size_t limit) {
    std::vector<TopIp> items;
    items.reserve(m.ip_counts.size());
    for (const auto& kv : m.ip_counts) {
        items.push_back(TopIp{kv.first, kv.second});
    }
    const size_t k = std::min(limit, items.size());
    std::partial_sort(
        items.begin(), items.begin() + static_cast<std::ptrdiff_t>(k), items.end(),
        [](const TopIp& a, const TopIp& b) {
            if (a.count != b.count) {
                return a.count > b.count;
            }
            return a.ip < b.ip;
        });
    items.resize(k);
    return items;
}

std::vector<TopUrl> compute_top_urls(const Metrics& m, size_t limit) {
    std::vector<TopUrl> items;
    items.reserve(m.url_counts.size());
    for (const auto& kv : m.url_counts) {
        items.push_back(TopUrl{kv.first, kv.second});
    }
    const size_t k = std::min(limit, items.size());
    std::partial_sort(
        items.begin(), items.begin() + static_cast<std::ptrdiff_t>(k), items.end(),
        [](const TopUrl& a, const TopUrl& b) {
            if (a.count != b.count) {
                return a.count > b.count;
            }
            return a.url < b.url;
        });
    items.resize(k);
    return items;
}

std::vector<TopSlowUrl> compute_top_slow_urls(const Metrics& m, size_t limit) {
    std::vector<TopSlowUrl> items;
    items.reserve(m.url_latencies.size());
    for (const auto& kv : m.url_latencies) {
        if (kv.second.count == 0) {
            continue;
        }
        items.push_back(TopSlowUrl{
            kv.first,
            kv.second.total_time / static_cast<double>(kv.second.count),
            kv.second.count
        });
    }
    const size_t k = std::min(limit, items.size());
    std::partial_sort(
        items.begin(), items.begin() + static_cast<std::ptrdiff_t>(k), items.end(),
        [](const TopSlowUrl& a, const TopSlowUrl& b) {
            if (a.avg_time != b.avg_time) {
                return a.avg_time > b.avg_time;
            }
            if (a.count != b.count) {
                return a.count > b.count;
            }
            return a.url < b.url;
        });
    items.resize(k);
    return items;
}

void print_metrics_report(const Metrics& m,
                          const IoStats& stats,
                          const std::string& label,
                          int threads) {
    const double elapsed = stats.elapsed_sec;
    const double rps = (elapsed > 0.0) ? (static_cast<double>(m.valid_requests) / elapsed) : 0.0;
    const double lps = (elapsed > 0.0) ? (static_cast<double>(m.total_lines) / elapsed) : 0.0;
    const double mib = static_cast<double>(m.total_bytes) / (1024.0 * 1024.0);
    const double file_mib = static_cast<double>(stats.file_bytes) / (1024.0 * 1024.0);

    std::cout << "====================================================================\n";
    std::cout << "  LogPulse (Avance Fase 1 - Modo Lote) | " << label
              << " | Hilos parseadores: " << threads << "\n";
    std::cout << "====================================================================\n";
    std::cout << std::fixed << std::setprecision(4);
    std::cout << "Resumen general:\n"
              << "  Lineas procesadas       : " << m.total_lines << "\n"
              << "  Peticiones validas      : " << m.valid_requests << "\n"
              << "  Lineas mal formadas     : " << m.malformed_lines << "\n"
              << "  Lineas sin tiempo       : " << m.lines_without_time << "\n"
              << "  Peticiones/seg (RPS)    : " << std::setprecision(2) << rps << "\n"
              << "  Rendimiento total       : " << lps << " lineas/s\n"
              << "  Bytes transferidos      : " << m.total_bytes
              << " (" << std::setprecision(2) << mib << " MiB)\n";

    std::cout << "\nDistribucion de codigos HTTP:\n"
              << "  2xx : " << m.status_2xx << "\n"
              << "  3xx : " << m.status_3xx << "\n"
              << "  4xx : " << m.status_4xx << "\n"
              << "  5xx : " << m.status_5xx << "\n";
    if (m.status_other > 0) {
        std::cout << "  Otros: " << m.status_other << "\n";
    }

    std::cout << "\nRendimiento, memoria y fallos de pagina:\n"
              << std::setprecision(4)
              << "  Tiempo total            : " << elapsed << " s\n"
              << std::setprecision(2)
              << "  Tamano de entrada       : " << stats.file_bytes
              << " B (" << file_mib << " MiB)\n"
              << "  Fallos de pagina menores: " << stats.minor_faults << "\n"
              << "  Fallos de pagina mayores: " << stats.major_faults << "\n"
              << "  VmRSS (antes -> despues): " << stats.vmrss_before_kb
              << " KB -> " << stats.vmrss_after_kb << " KB\n"
              << "  VmHWM (pico residente)  : " << stats.vmhwm_kb << " KB\n";

    const auto top_ips = compute_top_ips(m, 10);
    std::cout << "\nTop 10 IPs con mas peticiones:\n";
    for (size_t i = 0; i < top_ips.size(); ++i) {
        std::cout << "  " << std::setw(2) << (i + 1) << ". "
                  << std::left << std::setw(18) << top_ips[i].ip << std::right
                  << std::setw(10) << top_ips[i].count << " reqs\n";
    }

    const auto top_urls = compute_top_urls(m, 10);
    std::cout << "\nTop 10 URLs mas solicitadas:\n";
    for (size_t i = 0; i < top_urls.size(); ++i) {
        std::cout << "  " << std::setw(2) << (i + 1) << ". "
                  << std::left << std::setw(30) << top_urls[i].url << std::right
                  << std::setw(10) << top_urls[i].count << " reqs\n";
    }

    const auto top_slow = compute_top_slow_urls(m, 10);
    std::cout << "\nTop 10 URLs con mayor tiempo de respuesta promedio:\n";
    std::cout << std::setprecision(4);
    for (size_t i = 0; i < top_slow.size(); ++i) {
        std::cout << "  " << std::setw(2) << (i + 1) << ". "
                  << std::left << std::setw(30) << top_slow[i].url << std::right
                  << std::setw(8) << top_slow[i].avg_time << " s"
                  << "  (" << top_slow[i].count << " muestras)\n";
    }
    std::cout << "====================================================================\n";
}

void print_io_comparison(const Metrics& mmap_metrics,
                         const IoStats& mmap_stats,
                         const Metrics& read_metrics,
                         const IoStats& read_stats,
                         int threads) {
    const double mmap_lps = (mmap_stats.elapsed_sec > 0.0)
        ? (static_cast<double>(mmap_metrics.total_lines) / mmap_stats.elapsed_sec)
        : 0.0;
    const double read_lps = (read_stats.elapsed_sec > 0.0)
        ? (static_cast<double>(read_metrics.total_lines) / read_stats.elapsed_sec)
        : 0.0;
    const bool exact_match =
        (mmap_metrics.total_lines == read_metrics.total_lines) &&
        (mmap_metrics.valid_requests == read_metrics.valid_requests) &&
        (mmap_metrics.malformed_lines == read_metrics.malformed_lines) &&
        (mmap_metrics.total_bytes == read_metrics.total_bytes);

    std::cout << "\n==================== COMPARATIVA mmap() vs read() ====================\n";
    std::cout << "Hilos parseadores: " << threads
              << " | Coincidencia exacta de metricas: "
              << (exact_match ? "SI" : "NO") << "\n";
    std::cout << std::fixed;
    std::cout << std::left << std::setw(28) << "Metrica"
              << std::right << std::setw(18) << "mmap()"
              << std::setw(18) << "read()" << "\n";
    std::cout << "--------------------------------------------------------------------\n";
    std::cout << std::left << std::setw(28) << "Tiempo (s)"
              << std::right << std::setw(18) << std::setprecision(4) << mmap_stats.elapsed_sec
              << std::setw(18) << read_stats.elapsed_sec << "\n";
    std::cout << std::left << std::setw(28) << "Rendimiento (lineas/s)"
              << std::right << std::setw(18) << std::setprecision(1) << mmap_lps
              << std::setw(18) << read_lps << "\n";
    std::cout << std::left << std::setw(28) << "Fallos menores (ru_minflt)"
              << std::right << std::setw(18) << mmap_stats.minor_faults
              << std::setw(18) << read_stats.minor_faults << "\n";
    std::cout << std::left << std::setw(28) << "Fallos mayores (ru_majflt)"
              << std::right << std::setw(18) << mmap_stats.major_faults
              << std::setw(18) << read_stats.major_faults << "\n";
    std::cout << std::left << std::setw(28) << "VmRSS despues (KB)"
              << std::right << std::setw(18) << mmap_stats.vmrss_after_kb
              << std::setw(18) << read_stats.vmrss_after_kb << "\n";
    std::cout << std::left << std::setw(28) << "VmHWM pico (KB)"
              << std::right << std::setw(18) << mmap_stats.vmhwm_kb
              << std::setw(18) << read_stats.vmhwm_kb << "\n";
    std::cout << "====================================================================\n";
}

bool export_metrics_csv(const std::string& path,
                        const Metrics& m,
                        const IoStats& stats) {
    std::error_code ec;
    std::filesystem::path fs_path(path);
    if (fs_path.has_parent_path()) {
        std::filesystem::create_directories(fs_path.parent_path(), ec);
        if (ec) {
            std::cerr << "Error creando directorio para CSV: " << ec.message() << "\n";
            return false;
        }
    }

    const double rps = (stats.elapsed_sec > 0.0)
        ? (static_cast<double>(m.valid_requests) / stats.elapsed_sec)
        : 0.0;

    std::ostringstream oss;
    oss << std::fixed << std::setprecision(6);
    oss << "section,key,value,extra\n";
    oss << "summary,total_lines," << m.total_lines << ",\n";
    oss << "summary,valid_requests," << m.valid_requests << ",\n";
    oss << "summary,malformed_lines," << m.malformed_lines << ",\n";
    oss << "summary,lines_without_time," << m.lines_without_time << ",\n";
    oss << "summary,requests_per_sec," << rps << ",\n";
    oss << "summary,total_bytes," << m.total_bytes << ",\n";
    oss << "http_status,2xx," << m.status_2xx << ",\n";
    oss << "http_status,3xx," << m.status_3xx << ",\n";
    oss << "http_status,4xx," << m.status_4xx << ",\n";
    oss << "http_status,5xx," << m.status_5xx << ",\n";
    oss << "http_status,other," << m.status_other << ",\n";
    oss << "io_memory,elapsed_sec," << stats.elapsed_sec << ",\n";
    oss << "io_memory,file_bytes," << stats.file_bytes << ",\n";
    oss << "io_memory,minor_faults," << stats.minor_faults << ",\n";
    oss << "io_memory,major_faults," << stats.major_faults << ",\n";
    oss << "io_memory,vmrss_before_kb," << stats.vmrss_before_kb << ",\n";
    oss << "io_memory,vmrss_after_kb," << stats.vmrss_after_kb << ",\n";
    oss << "io_memory,vmhwm_kb," << stats.vmhwm_kb << ",\n";

    for (const auto& item : compute_top_ips(m, 10)) {
        oss << "top_ip," << csv_escape(item.ip) << "," << item.count << ",\n";
    }
    for (const auto& item : compute_top_urls(m, 10)) {
        oss << "top_url," << csv_escape(item.url) << "," << item.count << ",\n";
    }
    for (const auto& item : compute_top_slow_urls(m, 10)) {
        oss << "top_slow_url," << csv_escape(item.url) << "," << item.avg_time
            << "," << item.count << "\n";
    }

    const std::string csv_data = oss.str();
    int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        std::perror(("open(" + path + ")").c_str());
        return false;
    }

    const bool ok = write_all_fd(fd, csv_data.data(), csv_data.size());
    if (::close(fd) != 0) {
        std::perror("close");
        return false;
    }
    return ok;
}

static void copy_cstr(char* dst, size_t dst_cap, const std::string& src) {
    if (dst_cap == 0) {
        return;
    }
    const size_t n = std::min(src.size(), dst_cap - 1);
    if (n > 0) {
        std::memcpy(dst, src.data(), n);
    }
    dst[n] = '\0';
}

void fill_shm_snapshot(const Metrics& m,
                       const IoStats& stats,
                       ShmMetricsSnapshot& out,
                       uint64_t rotation_count) {
    std::memset(&out, 0, sizeof(out));

    out.total_lines = m.total_lines;
    out.valid_requests = m.valid_requests;
    out.malformed_lines = m.malformed_lines;
    out.lines_without_time = m.lines_without_time;
    out.status_2xx = m.status_2xx;
    out.status_3xx = m.status_3xx;
    out.status_4xx = m.status_4xx;
    out.status_5xx = m.status_5xx;
    out.status_other = m.status_other;
    out.total_bytes = m.total_bytes;

    out.elapsed_sec = stats.elapsed_sec;
    out.minor_faults = stats.minor_faults;
    out.major_faults = stats.major_faults;
    out.vmrss_before_kb = stats.vmrss_before_kb;
    out.vmrss_after_kb = stats.vmrss_after_kb;
    out.vmhwm_kb = stats.vmhwm_kb;
    out.file_bytes = stats.file_bytes;
    out.rotation_count = rotation_count;

    const auto ips = compute_top_ips(m, kMaxTopItems);
    out.top_ip_count = static_cast<uint32_t>(std::min(ips.size(), kMaxTopItems));
    for (uint32_t i = 0; i < out.top_ip_count; ++i) {
        copy_cstr(out.top_ips[i].ip, kMaxIpLen, ips[i].ip);
        out.top_ips[i].count = ips[i].count;
    }

    const auto urls = compute_top_urls(m, kMaxTopItems);
    out.top_url_count = static_cast<uint32_t>(std::min(urls.size(), kMaxTopItems));
    for (uint32_t i = 0; i < out.top_url_count; ++i) {
        copy_cstr(out.top_urls[i].url, kMaxUrlLen, urls[i].url);
        out.top_urls[i].count = urls[i].count;
    }

    const auto slow = compute_top_slow_urls(m, kMaxTopItems);
    out.top_slow_count = static_cast<uint32_t>(std::min(slow.size(), kMaxTopItems));
    for (uint32_t i = 0; i < out.top_slow_count; ++i) {
        copy_cstr(out.top_slow_urls[i].url, kMaxUrlLen, slow[i].url);
        out.top_slow_urls[i].avg_time = slow[i].avg_time;
        out.top_slow_urls[i].count = slow[i].count;
    }
}

void merge_shm_snapshot(const ShmMetricsSnapshot& snap,
                        Metrics& dst_metrics,
                        IoStats& dst_stats,
                        bool is_first) {
    dst_metrics.total_lines += snap.total_lines;
    dst_metrics.valid_requests += snap.valid_requests;
    dst_metrics.malformed_lines += snap.malformed_lines;
    dst_metrics.lines_without_time += snap.lines_without_time;
    dst_metrics.status_2xx += snap.status_2xx;
    dst_metrics.status_3xx += snap.status_3xx;
    dst_metrics.status_4xx += snap.status_4xx;
    dst_metrics.status_5xx += snap.status_5xx;
    dst_metrics.status_other += snap.status_other;
    dst_metrics.total_bytes += snap.total_bytes;

    const uint32_t nip = std::min<uint32_t>(snap.top_ip_count, static_cast<uint32_t>(kMaxTopItems));
    for (uint32_t i = 0; i < nip; ++i) {
        dst_metrics.ip_counts[std::string(snap.top_ips[i].ip)] += snap.top_ips[i].count;
    }

    const uint32_t nurl = std::min<uint32_t>(snap.top_url_count, static_cast<uint32_t>(kMaxTopItems));
    for (uint32_t i = 0; i < nurl; ++i) {
        dst_metrics.url_counts[std::string(snap.top_urls[i].url)] += snap.top_urls[i].count;
    }

    const uint32_t nslow = std::min<uint32_t>(snap.top_slow_count, static_cast<uint32_t>(kMaxTopItems));
    for (uint32_t i = 0; i < nslow; ++i) {
        UrlLatency& lat = dst_metrics.url_latencies[std::string(snap.top_slow_urls[i].url)];
        lat.total_time += snap.top_slow_urls[i].avg_time * static_cast<double>(snap.top_slow_urls[i].count);
        lat.count += snap.top_slow_urls[i].count;
    }

    if (is_first) {
        dst_stats.vmrss_before_kb = snap.vmrss_before_kb;
    }
    dst_stats.elapsed_sec += snap.elapsed_sec;
    dst_stats.minor_faults += snap.minor_faults;
    dst_stats.major_faults += snap.major_faults;
    dst_stats.file_bytes += snap.file_bytes;
    dst_stats.vmrss_after_kb = snap.vmrss_after_kb;
    dst_stats.vmhwm_kb = std::max(dst_stats.vmhwm_kb, snap.vmhwm_kb);
}

void print_live_status_line(const Metrics& m,
                            const IoStats& stats,
                            uint64_t rotations,
                            int alive_workers,
                            int total_workers) {
    const double rps = (stats.elapsed_sec > 0.0)
        ? (static_cast<double>(m.valid_requests) / stats.elapsed_sec)
        : 0.0;
    std::cout << "[en vivo] Trabajadores: " << alive_workers << "/" << total_workers
              << " | Lineas: " << m.total_lines
              << " | Validas: " << m.valid_requests
              << " (" << std::fixed << std::setprecision(1) << rps << " req/s)"
              << " | 2xx/3xx/4xx/5xx: " << m.status_2xx << "/" << m.status_3xx
              << "/" << m.status_4xx << "/" << m.status_5xx
              << " | Mal: " << m.malformed_lines
              << " | Rotaciones: " << rotations
              << " | RSS: " << stats.vmrss_after_kb << " KB\n"
              << std::flush;
}

}  // namespace logpulse
