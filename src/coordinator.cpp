#include "coordinator.hpp"

#include "ipc.hpp"
#include "metrics.hpp"
#include "signals.hpp"
#include "worker.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>

namespace logpulse {

namespace {

bool set_nonblocking(int fd) {
    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return false;
    }
    return ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

bool try_read_status_msg(int fd,
                         char* rx_buf,
                         size_t& rx_len,
                         StatusMessage& out,
                         bool& eof) {
    eof = false;
    while (rx_len < sizeof(StatusMessage)) {
        ssize_t n = ::read(fd, rx_buf + rx_len, sizeof(StatusMessage) - rx_len);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return false;
            }
            eof = true;
            return false;
        }
        if (n == 0) {
            eof = true;
            return false;
        }
        rx_len += static_cast<size_t>(n);
    }
    std::memcpy(&out, rx_buf, sizeof(StatusMessage));
    rx_len = 0;
    return true;
}

void merge_all_valid_slots(SharedMemorySegment& shm,
                           size_t num_workers,
                           Metrics& out_metrics,
                           IoStats& out_stats,
                           uint64_t& total_rotations,
                           bool& had_any_valid) {
    out_metrics = Metrics{};
    out_stats = IoStats{};
    total_rotations = 0;
    had_any_valid = false;

    bool first_valid = true;
    for (size_t i = 0; i < num_workers; ++i) {
        ShmWorkerSlot slot{};
        if (shm.read_snapshot(static_cast<uint32_t>(i), slot) && slot.valid == 1) {
            merge_shm_snapshot(slot.snapshot, out_metrics, out_stats, first_valid);
            total_rotations += slot.snapshot.rotation_count;
            first_valid = false;
            had_any_valid = true;
        }
    }
}

}  // namespace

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
                    worker_ok = shm.publish_snapshot(
                        idx,
                        my_pid,
                        snap,
                        WorkerState::Finished);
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

    uint64_t ignored_rots = 0;
    bool had_valid = false;
    merge_all_valid_slots(shm, child_pids.size(), out_metrics, out_stats, ignored_rots, had_valid);
    if (!had_valid && !child_pids.empty()) {
        all_ok = false;
    }

    const auto t_end = std::chrono::steady_clock::now();
    out_stats.elapsed_sec = std::chrono::duration<double>(t_end - t_start).count();

    shm.cleanup();
    return all_ok;
}

bool run_live_coordinator(const std::vector<std::string>& files,
                          int num_parsers,
                          int duration_sec,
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
    if (num_parsers < 1 || num_parsers > 16) {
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
    int stop_pipe[2] = {-1, -1};
    if (::pipe(status_pipe) != 0) {
        std::perror("pipe(status)");
        shm.cleanup();
        return false;
    }
    if (::pipe(stop_pipe) != 0) {
        std::perror("pipe(stop)");
        ::close(status_pipe[0]);
        ::close(status_pipe[1]);
        shm.cleanup();
        return false;
    }

    SignalChannel sigs;
    if (!sigs.install()) {
        ::close(status_pipe[0]);
        ::close(status_pipe[1]);
        ::close(stop_pipe[0]);
        ::close(stop_pipe[1]);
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
            sigs.reset_for_child();
            ::close(status_pipe[0]);
            ::close(stop_pipe[1]);

            const pid_t my_pid = ::getpid();
            const auto idx = static_cast<uint32_t>(i);
            write_status_msg(status_pipe[1], StatusMessage{my_pid, idx, StatusEvent::Started, 0});

            const bool ok = run_live_worker(
                files[i], num_parsers, idx, shm, status_pipe[1], stop_pipe[0]);

            write_status_msg(
                status_pipe[1],
                StatusMessage{
                    my_pid,
                    idx,
                    ok ? StatusEvent::Finished : StatusEvent::Error,
                    ok ? 0 : 1
                });

            ::close(status_pipe[1]);
            ::close(stop_pipe[0]);
            shm.cleanup();
            out_is_child = true;
            out_child_exit = ok ? 0 : 1;
            return ok;
        }

        child_pids.push_back(pid);
    }

    ::close(status_pipe[1]);
    ::close(stop_pipe[0]);

    int status_read_fd = status_pipe[0];
    int stop_write_fd = stop_pipe[1];
    set_nonblocking(status_read_fd);

    const size_t nworkers = child_pids.size();
    std::vector<bool> alive(nworkers, true);
    std::vector<bool> reaped(nworkers, false);
    bool any_worker_crashed = fork_failed;
    bool stop_requested = fork_failed;
    int alive_count = static_cast<int>(nworkers);

    char rx_buf[sizeof(StatusMessage)]{};
    size_t rx_len = 0;

    auto last_report = std::chrono::steady_clock::now();

    auto report_child_exit = [&](size_t idx, pid_t pid, int wstatus) {
        if (WIFSIGNALED(wstatus)) {
            std::cout << "[coordinador] ALERTA: Trabajador " << idx
                      << " (PID=" << pid << ") terminado por senal "
                      << WTERMSIG(wstatus) << ".\n" << std::flush;
            any_worker_crashed = true;
        } else if (!WIFEXITED(wstatus) || WEXITSTATUS(wstatus) != 0) {
            std::cout << "[coordinador] ALERTA: Trabajador " << idx
                      << " (PID=" << pid << ") finalizo con error.\n" << std::flush;
            any_worker_crashed = true;
        }
    };

    auto reap_nonblocking = [&]() {
        while (true) {
            int wstatus = 0;
            pid_t wp = ::waitpid(-1, &wstatus, WNOHANG);
            if (wp <= 0) {
                break;
            }
            for (size_t i = 0; i < nworkers; ++i) {
                if (child_pids[i] == wp) {
                    if (alive[i]) {
                        alive[i] = false;
                        --alive_count;
                    }
                    reaped[i] = true;
                    report_child_exit(i, wp, wstatus);
                    break;
                }
            }
        }
    };

    auto drain_status_pipe = [&]() {
        if (status_read_fd < 0) {
            return;
        }
        while (true) {
            StatusMessage msg{};
            bool eof = false;
            if (!try_read_status_msg(status_read_fd, rx_buf, rx_len, msg, eof)) {
                if (eof) {
                    ::close(status_read_fd);
                    status_read_fd = -1;
                }
                break;
            }
            if (msg.event == StatusEvent::Rotated && msg.worker_index < nworkers) {
                std::cout << "[coordinador] Rotacion detectada en '"
                          << files[msg.worker_index] << "' (PID=" << msg.pid
                          << ", total=" << msg.exit_code << ").\n" << std::flush;
            } else if (msg.event == StatusEvent::Error && msg.worker_index < nworkers) {
                std::cout << "[coordinador] Trabajador " << msg.worker_index
                          << " (PID=" << msg.pid << ") reporto error.\n" << std::flush;
                any_worker_crashed = true;
            }
        }
    };

    while (!stop_requested && alive_count > 0) {
        const auto now = std::chrono::steady_clock::now();
        if (duration_sec > 0) {
            const double elapsed = std::chrono::duration<double>(now - t_start).count();
            if (elapsed >= static_cast<double>(duration_sec)) {
                break;
            }
        }

        int timeout_ms = 500;
        if (duration_sec > 0) {
            const auto deadline = t_start + std::chrono::seconds(duration_sec);
            const auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            timeout_ms = static_cast<int>(std::clamp<long long>(rem_ms, 20, 500));
        }

        struct pollfd pfds[2]{};
        nfds_t nfds = 0;
        int sig_idx = -1;
        int pipe_idx = -1;

        if (sigs.read_fd() >= 0) {
            sig_idx = static_cast<int>(nfds);
            pfds[nfds].fd = sigs.read_fd();
            pfds[nfds].events = POLLIN;
            ++nfds;
        }
        if (status_read_fd >= 0) {
            pipe_idx = static_cast<int>(nfds);
            pfds[nfds].fd = status_read_fd;
            pfds[nfds].events = POLLIN;
            ++nfds;
        }

        int pr = ::poll(pfds, nfds, timeout_ms);
        if (pr < 0 && errno != EINTR) {
            std::perror("poll(coordinator)");
            break;
        }

        if (sig_idx >= 0 && (pfds[sig_idx].revents & POLLIN)) {
            bool chld = false;
            sigs.drain_signals(stop_requested, chld);
            if (chld) {
                reap_nonblocking();
            }
        } else {
            bool chld = false;
            sigs.drain_signals(stop_requested, chld);
            if (chld) {
                reap_nonblocking();
            }
        }

        if (pipe_idx >= 0 && (pfds[pipe_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            drain_status_pipe();
        }

        const auto after = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::milliseconds>(after - last_report).count() >= 1000) {
            Metrics snap_m;
            IoStats snap_st;
            uint64_t total_rots = 0;
            bool had_valid = false;
            merge_all_valid_slots(shm, nworkers, snap_m, snap_st, total_rots, had_valid);
            if (had_valid) {
                snap_st.elapsed_sec = std::chrono::duration<double>(after - t_start).count();
                print_live_status_line(
                    snap_m, snap_st, total_rots, alive_count, static_cast<int>(nworkers));
            }
            last_report = after;
        }
    }

    // Signal all live workers to drain and shut down cleanly
    if (stop_write_fd >= 0) {
        ::close(stop_write_fd);
        stop_write_fd = -1;
    }

    for (size_t i = 0; i < nworkers; ++i) {
        if (reaped[i]) {
            continue;
        }
        int wstatus = 0;
        pid_t r = -1;
        do {
            r = ::waitpid(child_pids[i], &wstatus, 0);
        } while (r < 0 && errno == EINTR);
        reaped[i] = true;
        if (r > 0) {
            report_child_exit(i, child_pids[i], wstatus);
        }
    }

    drain_status_pipe();
    if (status_read_fd >= 0) {
        ::close(status_read_fd);
        status_read_fd = -1;
    }

    uint64_t final_rots = 0;
    bool had_valid = false;
    merge_all_valid_slots(shm, nworkers, out_metrics, out_stats, final_rots, had_valid);

    const auto t_end = std::chrono::steady_clock::now();
    out_stats.elapsed_sec = std::chrono::duration<double>(t_end - t_start).count();

    sigs.restore();
    shm.cleanup();

    return !any_worker_crashed;
}

}  // namespace logpulse
