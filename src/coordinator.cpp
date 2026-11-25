#include "coordinator.hpp"

#include "ipc.hpp"
#include "metrics.hpp"
#include "worker.hpp"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <iostream>
#include <sys/wait.h>
#include <unistd.h>

namespace logpulse {

bool run_multiprocess_batch(const std::vector<std::string>& files,
                            IoMode io_mode,
                            int num_parsers,
                            Metrics& out_metrics,
                            IoStats& out_stats,
                            bool& out_is_child,
                            int& out_child_exit) {
    out_is_child = false;
    out_child_exit = 0;

    if (files.empty() || files.size() > kMaxWorkers) {
        std::cerr << "Error: la cantidad de archivos debe estar entre 1 y "
                  << kMaxWorkers << ".\n";
        return false;
    }

    out_metrics = Metrics{};
    out_stats = IoStats{};

    const auto t_start = std::chrono::steady_clock::now();

    const std::string shm_name = "/logpulse_shm_" + std::to_string(::getpid());
    SharedMemorySegment shm;
    if (!shm.create(shm_name, static_cast<uint32_t>(files.size()))) {
        return false;
    }

    int status_pipe[2] = {-1, -1};
    if (::pipe(status_pipe) != 0) {
        std::perror("pipe");
        shm.cleanup();
        return false;
    }

    std::fflush(nullptr);

    std::vector<pid_t> child_pids;
    child_pids.reserve(files.size());
    bool fork_failed = false;

    for (size_t i = 0; i < files.size(); ++i) {
        pid_t pid = ::fork();
        if (pid < 0) {
            std::perror("fork");
            fork_failed = true;
            break;
        }

        if (pid == 0) {
            ::close(status_pipe[0]);

            const pid_t my_pid = ::getpid();
            const auto idx = static_cast<uint32_t>(i);
            write_status_msg(status_pipe[1], StatusMessage{my_pid, idx, StatusEvent::Started, 0});

            bool worker_ok = false;
            {
                Metrics local_metrics;
                IoStats local_stats;
                worker_ok = run_batch_analysis(
                    files[i], io_mode, num_parsers, local_metrics, local_stats);
                if (worker_ok) {
                    ShmMetricsSnapshot snap{};
                    fill_shm_snapshot(local_metrics, local_stats, snap);
                    worker_ok = shm.publish_snapshot(idx, my_pid, snap);
                }
            }

            write_status_msg(
                status_pipe[1],
                StatusMessage{
                    my_pid,
                    idx,
                    worker_ok ? StatusEvent::Finished : StatusEvent::Error,
                    worker_ok ? 0 : 1
                });

            ::close(status_pipe[1]);
            shm.cleanup();
            out_is_child = true;
            out_child_exit = worker_ok ? 0 : 1;
            return worker_ok;
        }

        child_pids.push_back(pid);
    }

    ::close(status_pipe[1]);

    StatusMessage msg{};
    while (read_status_msg(status_pipe[0], msg)) {
        if (msg.event == StatusEvent::Error) {
            std::cerr << "[coordinador] Trabajador " << msg.worker_index
                      << " (PID=" << msg.pid << ") reporto error (codigo="
                      << msg.exit_code << ").\n";
        }
    }
    ::close(status_pipe[0]);

    bool all_ok = !fork_failed;
    for (size_t i = 0; i < child_pids.size(); ++i) {
        int wstatus = 0;
        pid_t r = -1;
        do {
            r = ::waitpid(child_pids[i], &wstatus, 0);
        } while (r < 0 && errno == EINTR);

        if (r < 0) {
            std::perror("waitpid");
            all_ok = false;
            continue;
        }
        if (WIFSIGNALED(wstatus)) {
            std::cerr << "[coordinador] Trabajador " << i
                      << " (PID=" << child_pids[i]
                      << ") terminado por senal " << WTERMSIG(wstatus) << ".\n";
            all_ok = false;
        } else if (!WIFEXITED(wstatus) || WEXITSTATUS(wstatus) != 0) {
            all_ok = false;
        }
    }

    bool first_valid = true;
    for (size_t i = 0; i < child_pids.size(); ++i) {
        ShmWorkerSlot slot{};
        if (shm.read_snapshot(static_cast<uint32_t>(i), slot) && slot.valid == 1) {
            merge_shm_snapshot(slot.snapshot, out_metrics, out_stats, first_valid);
            first_valid = false;
        } else {
            all_ok = false;
        }
    }

    const auto t_end = std::chrono::steady_clock::now();
    out_stats.elapsed_sec = std::chrono::duration<double>(t_end - t_start).count();

    shm.cleanup();
    return all_ok;
}

}  // namespace logpulse
