#include "worker.hpp"

#include "bounded_queue.hpp"
#include "metrics.hpp"
#include "parser.hpp"
#include "reader.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <thread>
#include <vector>

namespace logpulse {

bool run_batch_analysis(const std::string& path,
                        IoMode io_mode,
                        int num_parsers,
                        Metrics& out_metrics,
                        IoStats& out_stats) {
    if (num_parsers < 1 || num_parsers > 16) {
        return false;
    }

    out_metrics = Metrics{};
    out_stats = IoStats{};

    long vmrss_before = 0;
    long vmhwm_before = 0;
    read_proc_memory_kb(vmrss_before, vmhwm_before);

    struct rusage ru_start {};
    capture_rusage(ru_start);
    const auto t_start = std::chrono::steady_clock::now();

    MmapFile mapped;
    size_t read_file_bytes = 0;

    if (io_mode == IoMode::Mmap) {
        if (!mapped.open_and_map(path)) {
            return false;
        }
        out_stats.file_bytes = mapped.size();
    }

    constexpr size_t kQueueCapacity = 64;
    constexpr size_t kBatchLines = 2048;
    BoundedQueue queue(kQueueCapacity);

    std::vector<Metrics> local_metrics(static_cast<size_t>(num_parsers));
    std::atomic<bool> producer_ok{true};

    std::thread reader_thread([&]() {
        if (io_mode == IoMode::Mmap) {
            if (!produce_batches_mmap(mapped, queue, kBatchLines, num_parsers)) {
                producer_ok.store(false);
            }
        } else {
            if (!produce_batches_read(path, queue, kBatchLines, num_parsers, read_file_bytes)) {
                producer_ok.store(false);
            }
        }
    });

    std::vector<std::thread> parser_threads;
    parser_threads.reserve(static_cast<size_t>(num_parsers));
    for (int i = 0; i < num_parsers; ++i) {
        parser_threads.emplace_back([&, i]() {
            Metrics& local = local_metrics[static_cast<size_t>(i)];
            LineBatch batch;
            LogEntry entry;
            while (true) {
                queue.pop(batch);
                if (batch.is_poison) {
                    break;
                }
                for (std::string_view line : batch.lines) {
                    if (parse_log_line(line, entry)) {
                        record_entry(local, entry);
                    } else {
                        record_malformed(local);
                    }
                }
                batch = LineBatch{};
            }
        });
    }

    reader_thread.join();
    for (auto& t : parser_threads) {
        t.join();
    }

    if (io_mode == IoMode::Mmap) {
        mapped.close_unmap();
    } else {
        out_stats.file_bytes = read_file_bytes;
    }

    for (const auto& local : local_metrics) {
        merge_metrics(out_metrics, local);
    }

    const auto t_end = std::chrono::steady_clock::now();
    struct rusage ru_end {};
    capture_rusage(ru_end);

    long vmrss_after = 0;
    long vmhwm_after = 0;
    read_proc_memory_kb(vmrss_after, vmhwm_after);

    out_stats.elapsed_sec = std::chrono::duration<double>(t_end - t_start).count();
    out_stats.minor_faults = ru_end.ru_minflt - ru_start.ru_minflt;
    out_stats.major_faults = ru_end.ru_majflt - ru_start.ru_majflt;
    out_stats.vmrss_before_kb = vmrss_before;
    out_stats.vmrss_after_kb = vmrss_after;
    out_stats.vmhwm_kb = vmhwm_after;

    return producer_ok.load();
}

}  // namespace logpulse
