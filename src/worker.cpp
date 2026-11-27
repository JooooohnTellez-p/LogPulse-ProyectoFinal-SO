#include "worker.hpp"

#include "bounded_queue.hpp"
#include "live_watcher.hpp"
#include "metrics.hpp"
#include "parser.hpp"
#include "reader.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <thread>
#include <unistd.h>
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
    const bool is_gz = has_gz_extension(path);

    if (!is_gz && io_mode == IoMode::Mmap) {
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
        if (is_gz) {
            if (!produce_batches_gzip(path, queue, kBatchLines, num_parsers, read_file_bytes)) {
                producer_ok.store(false);
            }
        } else if (io_mode == IoMode::Mmap) {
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

    if (!is_gz && io_mode == IoMode::Mmap) {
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

bool run_live_worker(const std::string& path,
                     int num_parsers,
                     uint32_t worker_index,
                     SharedMemorySegment& shm,
                     int status_pipe_fd,
                     int stop_fd,
                     uint64_t resume_inode,
                     uint64_t resume_offset) {
    if (num_parsers < 1 || num_parsers > 16) {
        return false;
    }

    long vmrss_before = 0;
    long vmhwm_before = 0;
    read_proc_memory_kb(vmrss_before, vmhwm_before);

    struct rusage ru_start {};
    capture_rusage(ru_start);
    const auto t_start = std::chrono::steady_clock::now();
    const pid_t my_pid = ::getpid();

    LiveFileWatcher watcher;
    if (!watcher.init(path, resume_inode, resume_offset)) {
        return false;
    }

    constexpr size_t kQueueCapacity = 64;
    constexpr size_t kLiveBatchLines = 512;
    BoundedQueue queue(kQueueCapacity);

    std::mutex agg_mtx;
    std::condition_variable pub_cv;
    Metrics shared_metrics;
    uint64_t rotation_count = 0;
    uint64_t last_inode = resume_inode;
    uint64_t last_offset = resume_offset;
    bool parsers_done = false;
    bool dirty = false;
    std::atomic<bool> reader_ok{true};

    auto publish_snapshot_state = [&](const Metrics& m,
                                      uint64_t rots,
                                      uint64_t ino,
                                      uint64_t off,
                                      WorkerState state) {
        const auto t_now = std::chrono::steady_clock::now();
        struct rusage ru_now {};
        capture_rusage(ru_now);

        long vmrss_now = 0;
        long vmhwm_now = 0;
        read_proc_memory_kb(vmrss_now, vmhwm_now);

        IoStats st{};
        st.elapsed_sec = std::chrono::duration<double>(t_now - t_start).count();
        st.minor_faults = ru_now.ru_minflt - ru_start.ru_minflt;
        st.major_faults = ru_now.ru_majflt - ru_start.ru_majflt;
        st.vmrss_before_kb = vmrss_before;
        st.vmrss_after_kb = vmrss_now;
        st.vmhwm_kb = vmhwm_now;

        ShmMetricsSnapshot shm_snap{};
        fill_shm_snapshot(m, st, shm_snap, rots);
        shm.publish_snapshot(worker_index, my_pid, shm_snap, state, ino, off);
    };

    // Publish initial empty RUNNING slot immediately so coordinator sees worker alive
    publish_snapshot_state(shared_metrics, 0, last_inode, last_offset, WorkerState::Running);

    std::thread reader_thread([&]() {
        bool ok = watcher.run_loop(
            queue,
            kLiveBatchLines,
            num_parsers,
            stop_fd,
            [&](uint64_t rot) {
                {
                    std::lock_guard<std::mutex> lk(agg_mtx);
                    rotation_count = rot;
                    dirty = true;
                }
                pub_cv.notify_one();
                if (status_pipe_fd >= 0) {
                    write_status_msg(
                        status_pipe_fd,
                        StatusMessage{
                            my_pid,
                            worker_index,
                            StatusEvent::Rotated,
                            static_cast<int32_t>(rot)
                        });
                }
            },
            [&](uint64_t ino, uint64_t off) {
                {
                    std::lock_guard<std::mutex> lk(agg_mtx);
                    last_inode = ino;
                    last_offset = off;
                    dirty = true;
                }
                pub_cv.notify_one();
            });
        if (!ok) {
            reader_ok.store(false);
        }
    });

    std::vector<std::thread> parser_threads;
    parser_threads.reserve(static_cast<size_t>(num_parsers));
    for (int i = 0; i < num_parsers; ++i) {
        parser_threads.emplace_back([&]() {
            LineBatch batch;
            LogEntry entry;
            while (true) {
                queue.pop(batch);
                if (batch.is_poison) {
                    break;
                }
                Metrics delta;
                for (std::string_view line : batch.lines) {
                    if (parse_log_line(line, entry)) {
                        record_entry(delta, entry);
                    } else {
                        record_malformed(delta);
                    }
                }
                batch = LineBatch{};

                if (delta.total_lines > 0) {
                    {
                        std::lock_guard<std::mutex> lk(agg_mtx);
                        merge_metrics(shared_metrics, delta);
                        dirty = true;
                    }
                    pub_cv.notify_one();
                }
            }
        });
    }

    std::thread publisher_thread([&]() {
        while (true) {
            Metrics copy_metrics;
            uint64_t copy_rots = 0;
            uint64_t copy_ino = 0;
            uint64_t copy_off = 0;
            bool done = false;
            bool should_publish = false;

            {
                std::unique_lock<std::mutex> lk(agg_mtx);
                pub_cv.wait_for(
                    lk,
                    std::chrono::milliseconds(250),
                    [&]() { return parsers_done || dirty; });
                done = parsers_done;
                if (dirty) {
                    copy_metrics = shared_metrics;
                    copy_rots = rotation_count;
                    copy_ino = last_inode;
                    copy_off = last_offset;
                    dirty = false;
                    should_publish = true;
                }
            }

            if (should_publish) {
                publish_snapshot_state(
                    copy_metrics, copy_rots, copy_ino, copy_off, WorkerState::Running);
            }
            if (done) {
                break;
            }
        }
    });

    reader_thread.join();
    for (auto& t : parser_threads) {
        t.join();
    }

    {
        std::lock_guard<std::mutex> lk(agg_mtx);
        parsers_done = true;
    }
    pub_cv.notify_one();
    publisher_thread.join();

    watcher.close_all();
    publish_snapshot_state(
        shared_metrics,
        rotation_count,
        last_inode,
        last_offset,
        reader_ok.load() ? WorkerState::Finished : WorkerState::Error);

    return reader_ok.load();
}

}  // namespace logpulse
