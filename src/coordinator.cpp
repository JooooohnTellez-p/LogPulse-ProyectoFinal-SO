#include "coordinator.hpp"

#include "ipc.hpp"
#include "metrics.hpp"
#include "signals.hpp"
#include "tui.hpp"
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
                           bool& had_any_valid,
                           std::vector<WorkerDisplayInfo>* worker_infos) {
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

            if (worker_infos && i < worker_infos->size()) {
                WorkerDisplayInfo& w = (*worker_infos)[i];
                w.rotations = slot.snapshot.rotation_count;
                w.lines = slot.snapshot.total_lines;
                if (w.state != WorkerState::Dead) {
                    w.state = static_cast<WorkerState>(slot.worker_state);
                }
            }
        }
    }
}

void handle_tui_keys(NcursesPanel& panel,
                     SharedMemorySegment& shm,
                     size_t nworkers,
                     const std::string& csv_export_path,
                     PanelState& panel_state,
                     bool& stop_requested,
                     bool& force_render) {
    PanelAction act = PanelAction::None;
    while ((act = panel.poll_key()) != PanelAction::None) {
        if (act == PanelAction::Quit) {
            stop_requested = true;
            break;
        } else if (act == PanelAction::TogglePause) {
            panel_state.paused = !panel_state.paused;
            panel_state.status_banner = panel_state.paused
                ? "Vista pausada (pulsa p para reanudar)"
                : "Vista reanudada";
            force_render = true;
        } else if (act == PanelAction::ExportCsv) {
            if (!panel_state.paused) {
                Metrics snap_m;
                IoStats snap_st;
                uint64_t rots = 0;
                bool had_valid = false;
                merge_all_valid_slots(
                    shm, nworkers, snap_m, snap_st, rots, had_valid, &panel_state.workers);
                if (had_valid) {
                    snap_st.elapsed_sec = panel_state.elapsed_sec;
                    panel_state.metrics = std::move(snap_m);
                    panel_state.stats = snap_st;
                    panel_state.total_rotations = rots;
                }
            }
            const std::string target =
                csv_export_path.empty() ? std::string("output/logpulse_export.csv") : csv_export_path;
            if (export_metrics_csv(target, panel_state.metrics, panel_state.stats)) {
                panel_state.status_banner = "CSV exportado en " + target;
            } else {
                panel_state.status_banner = "Error exportando CSV en " + target;
            }
            force_render = true;
        } else if (act == PanelAction::Resize) {
            force_render = true;
        }
    }
}

}  // namespace

bool run_multiprocess_batch(const std::vector<std::string>& files,
                            IoMode io_mode,
                            int num_parsers,
                            bool use_tui,
                            const std::string& csv_export_path,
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

    SignalChannel sigs;
    if (use_tui && !sigs.install()) {
        ::close(status_pipe[0]);
        ::close(status_pipe[1]);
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
            if (use_tui) {
                sigs.reset_for_child();
            }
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

    if (!use_tui) {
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
        merge_all_valid_slots(
            shm, child_pids.size(), out_metrics, out_stats, ignored_rots, had_valid, nullptr);
        if (!had_valid && !child_pids.empty()) {
            all_ok = false;
        }

        const auto t_end = std::chrono::steady_clock::now();
        out_stats.elapsed_sec = std::chrono::duration<double>(t_end - t_start).count();

        shm.cleanup();
        return all_ok;
    }

    // Interactive TUI path for batch mode
    int status_read_fd = status_pipe[0];
    set_nonblocking(status_read_fd);

    NcursesPanel panel;
    const bool tui_opened = panel.open();

    const size_t nworkers = child_pids.size();
    std::vector<bool> reaped(nworkers, false);
    int alive_count = static_cast<int>(nworkers);
    bool all_ok = !fork_failed;
    bool stop_requested = fork_failed;

    PanelState panel_state;
    panel_state.mode_label = (io_mode == IoMode::Mmap) ? "Modo Lote (mmap)" : "Modo Lote (read)";
    panel_state.threads = num_parsers;
    panel_state.workers.resize(nworkers);
    for (size_t i = 0; i < nworkers; ++i) {
        panel_state.workers[i].index = static_cast<uint32_t>(i);
        panel_state.workers[i].pid = child_pids[i];
        panel_state.workers[i].file = files[i];
        panel_state.workers[i].state = WorkerState::Running;
    }

    char rx_buf[sizeof(StatusMessage)]{};
    size_t rx_len = 0;
    auto last_render = std::chrono::steady_clock::now();
    bool batch_done_time_locked = false;
    double batch_elapsed = 0.0;

    if (tui_opened) {
        panel.render(panel_state);
    }

    while (!stop_requested) {
        struct pollfd pfds[3]{};
        nfds_t nfds = 0;
        int sig_idx = -1;
        int pipe_idx = -1;
        int tty_idx = -1;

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
        if (tui_opened) {
            tty_idx = static_cast<int>(nfds);
            pfds[nfds].fd = STDIN_FILENO;
            pfds[nfds].events = POLLIN;
            ++nfds;
        }

        int pr = ::poll(pfds, nfds, 200);
        if (pr < 0 && errno != EINTR) {
            break;
        }

        bool force_render = false;
        bool chld = false;
        (void)sig_idx;
        sigs.drain_signals(stop_requested, chld);

        if (chld) {
            while (true) {
                int wstatus = 0;
                pid_t wp = ::waitpid(-1, &wstatus, WNOHANG);
                if (wp <= 0) {
                    break;
                }
                for (size_t i = 0; i < nworkers; ++i) {
                    if (child_pids[i] == wp) {
                        if (!reaped[i]) {
                            reaped[i] = true;
                            --alive_count;
                        }
                        if (WIFSIGNALED(wstatus)) {
                            panel_state.workers[i].state = WorkerState::Dead;
                            panel_state.workers[i].term_signal = WTERMSIG(wstatus);
                            panel_state.status_banner =
                                "ALERTA: Trabajador " + std::to_string(i) +
                                " murio por senal " + std::to_string(WTERMSIG(wstatus));
                            all_ok = false;
                        } else if (!WIFEXITED(wstatus) || WEXITSTATUS(wstatus) != 0) {
                            panel_state.workers[i].state = WorkerState::Error;
                            all_ok = false;
                        } else {
                            panel_state.workers[i].state = WorkerState::Finished;
                        }
                        force_render = true;
                        break;
                    }
                }
            }
        }

        if (pipe_idx >= 0 && (pfds[pipe_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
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
                if (msg.event == StatusEvent::Error && msg.worker_index < nworkers) {
                    all_ok = false;
                    panel_state.workers[msg.worker_index].state = WorkerState::Error;
                    force_render = true;
                }
            }
        }

        if (alive_count == 0 && !batch_done_time_locked) {
            batch_done_time_locked = true;
            batch_elapsed = std::chrono::duration<double>(
                std::chrono::steady_clock::now() - t_start).count();
            panel_state.finished = true;
            if (panel_state.status_banner.empty()) {
                panel_state.status_banner = "Analisis en lote completado (pulsa q para salir)";
            }
            force_render = true;
        }

        if (tui_opened && ((tty_idx >= 0 && (pfds[tty_idx].revents & POLLIN)) || force_render)) {
            handle_tui_keys(
                panel, shm, nworkers, csv_export_path, panel_state, stop_requested, force_render);
        } else if (tui_opened) {
            handle_tui_keys(
                panel, shm, nworkers, csv_export_path, panel_state, stop_requested, force_render);
        }

        const auto now = std::chrono::steady_clock::now();
        if (force_render || std::chrono::duration_cast<std::chrono::milliseconds>(now - last_render).count() >= 250) {
            if (!panel_state.paused) {
                Metrics snap_m;
                IoStats snap_st;
                uint64_t rots = 0;
                bool had_valid = false;
                merge_all_valid_slots(
                    shm, nworkers, snap_m, snap_st, rots, had_valid, &panel_state.workers);
                const double cur_elapsed = batch_done_time_locked
                    ? batch_elapsed
                    : std::chrono::duration<double>(now - t_start).count();
                panel_state.elapsed_sec = cur_elapsed;
                if (had_valid) {
                    snap_st.elapsed_sec = cur_elapsed;
                    panel_state.metrics = std::move(snap_m);
                    panel_state.stats = snap_st;
                    panel_state.total_rotations = rots;
                }
            }
            if (tui_opened) {
                panel.render(panel_state);
            }
            last_render = now;
        }

        if (!tui_opened && alive_count == 0) {
            break;
        }
    }

    panel.close();

    for (size_t i = 0; i < nworkers; ++i) {
        if (reaped[i]) {
            continue;
        }
        ::kill(child_pids[i], SIGTERM);
        int wstatus = 0;
        pid_t r = -1;
        do {
            r = ::waitpid(child_pids[i], &wstatus, 0);
        } while (r < 0 && errno == EINTR);
        if (r > 0 && (!WIFEXITED(wstatus) || WEXITSTATUS(wstatus) != 0)) {
            all_ok = false;
        }
    }

    if (status_read_fd >= 0) {
        ::close(status_read_fd);
    }

    uint64_t final_rots = 0;
    bool had_valid = false;
    merge_all_valid_slots(shm, nworkers, out_metrics, out_stats, final_rots, had_valid, nullptr);
    out_stats.elapsed_sec = batch_done_time_locked
        ? batch_elapsed
        : std::chrono::duration<double>(std::chrono::steady_clock::now() - t_start).count();

    sigs.restore();
    shm.cleanup();
    return all_ok;
}

bool run_live_coordinator(const std::vector<std::string>& files,
                          int num_parsers,
                          int duration_sec,
                          bool use_tui,
                          bool auto_restart,
                          const std::string& csv_export_path,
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

    std::vector<pid_t> child_pids(files.size(), -1);
    bool fork_failed = false;

    auto fork_live_worker = [&](size_t idx, uint64_t resume_ino, uint64_t resume_off, pid_t& out_pid) -> bool {
        std::fflush(nullptr);
        pid_t pid = ::fork();
        if (pid < 0) {
            std::perror("fork");
            return false;
        }
        if (pid == 0) {
            sigs.reset_for_child();
            ::close(status_pipe[0]);
            ::close(stop_pipe[1]);

            const pid_t my_pid = ::getpid();
            const auto widx = static_cast<uint32_t>(idx);
            write_status_msg(status_pipe[1], StatusMessage{my_pid, widx, StatusEvent::Started, 0});

            const bool ok = run_live_worker(
                files[idx],
                num_parsers,
                widx,
                shm,
                status_pipe[1],
                stop_pipe[0],
                resume_ino,
                resume_off);

            write_status_msg(
                status_pipe[1],
                StatusMessage{
                    my_pid,
                    widx,
                    ok ? StatusEvent::Finished : StatusEvent::Error,
                    ok ? 0 : 1
                });

            ::close(status_pipe[1]);
            ::close(stop_pipe[0]);
            shm.cleanup();
            out_is_child = true;
            out_child_exit = ok ? 0 : 1;
            return true;
        }
        out_pid = pid;
        return true;
    };

    for (size_t i = 0; i < files.size(); ++i) {
        pid_t pid = -1;
        if (!fork_live_worker(i, 0, 0, pid)) {
            fork_failed = true;
            break;
        }
        if (out_is_child) {
            return (out_child_exit == 0);
        }
        child_pids[i] = pid;
    }

    int status_read_fd = status_pipe[0];
    int status_write_fd = -1;
    int stop_read_fd = -1;
    int stop_write_fd = stop_pipe[1];
    if (auto_restart) {
        status_write_fd = status_pipe[1];
        stop_read_fd = stop_pipe[0];
    } else {
        ::close(status_pipe[1]);
        ::close(stop_pipe[0]);
    }
    set_nonblocking(status_read_fd);

    NcursesPanel panel;
    const bool tui_opened = use_tui ? panel.open() : false;

    const size_t nworkers = files.size();
    std::vector<bool> alive(nworkers, false);
    std::vector<bool> reaped(nworkers, true);
    int alive_count = 0;
    for (size_t i = 0; i < nworkers; ++i) {
        if (child_pids[i] > 0) {
            alive[i] = true;
            reaped[i] = false;
            ++alive_count;
        }
    }

    std::vector<Metrics> saved_metrics(nworkers);
    std::vector<IoStats> saved_stats(nworkers);
    std::vector<uint64_t> saved_rotations(nworkers, 0);
    std::vector<uint32_t> restarts(nworkers, 0);

    bool any_worker_crashed = fork_failed;
    bool stop_requested = fork_failed;

    PanelState panel_state;
    panel_state.mode_label = auto_restart
        ? "Modo En Vivo (inotify + SHM + relanzar)"
        : "Modo En Vivo (inotify + SHM)";
    panel_state.threads = num_parsers;
    panel_state.workers.resize(nworkers);
    for (size_t i = 0; i < nworkers; ++i) {
        panel_state.workers[i].index = static_cast<uint32_t>(i);
        panel_state.workers[i].pid = child_pids[i];
        panel_state.workers[i].file = files[i];
        panel_state.workers[i].state = (child_pids[i] > 0) ? WorkerState::Running : WorkerState::Error;
    }

    char rx_buf[sizeof(StatusMessage)]{};
    size_t rx_len = 0;
    auto last_report = std::chrono::steady_clock::now();

    auto merge_live_with_saved = [&](Metrics& dst_m,
                                     IoStats& dst_st,
                                     uint64_t& total_rots,
                                     bool& had_valid,
                                     std::vector<WorkerDisplayInfo>* w_infos) {
        dst_m = Metrics{};
        dst_st = IoStats{};
        total_rots = 0;
        had_valid = false;
        bool first_stat = true;

        for (size_t i = 0; i < nworkers; ++i) {
            if (restarts[i] > 0 || saved_metrics[i].total_lines > 0) {
                merge_metrics(dst_m, saved_metrics[i]);
                if (first_stat) {
                    dst_st.vmrss_before_kb = saved_stats[i].vmrss_before_kb;
                    first_stat = false;
                }
                dst_st.minor_faults += saved_stats[i].minor_faults;
                dst_st.major_faults += saved_stats[i].major_faults;
                dst_st.vmrss_after_kb = saved_stats[i].vmrss_after_kb;
                dst_st.vmhwm_kb = std::max(dst_st.vmhwm_kb, saved_stats[i].vmhwm_kb);
                total_rots += saved_rotations[i];
                had_valid = true;
            }

            ShmWorkerSlot slot{};
            uint64_t active_lines = 0;
            uint64_t active_rots = 0;
            if (shm.read_snapshot(static_cast<uint32_t>(i), slot) && slot.valid == 1) {
                merge_shm_snapshot(slot.snapshot, dst_m, dst_st, first_stat);
                first_stat = false;
                active_lines = slot.snapshot.total_lines;
                active_rots = slot.snapshot.rotation_count;
                total_rots += active_rots;
                had_valid = true;

                if (w_infos && i < w_infos->size() && (*w_infos)[i].state != WorkerState::Dead) {
                    (*w_infos)[i].state = static_cast<WorkerState>(slot.worker_state);
                }
            }

            if (w_infos && i < w_infos->size()) {
                (*w_infos)[i].lines = saved_metrics[i].total_lines + active_lines;
                (*w_infos)[i].rotations = saved_rotations[i] + active_rots;
                (*w_infos)[i].restarts = restarts[i];
            }
        }
    };

    if (tui_opened) {
        panel.render(panel_state);
    }

    constexpr uint32_t kMaxRestartsPerWorker = 5;

    auto report_child_exit = [&](size_t idx, pid_t pid, int wstatus) {
        if (WIFSIGNALED(wstatus)) {
            if (auto_restart && !stop_requested && restarts[idx] < kMaxRestartsPerWorker) {
                ShmWorkerSlot slot{};
                uint64_t resume_ino = 0;
                uint64_t resume_off = 0;
                if (shm.read_snapshot(static_cast<uint32_t>(idx), slot) && slot.valid == 1) {
                    resume_ino = slot.last_inode;
                    resume_off = slot.last_offset;
                    merge_shm_snapshot(
                        slot.snapshot,
                        saved_metrics[idx],
                        saved_stats[idx],
                        saved_metrics[idx].total_lines == 0 && restarts[idx] == 0);
                    saved_rotations[idx] += slot.snapshot.rotation_count;
                }
                shm.reset_slot(static_cast<uint32_t>(idx), WorkerState::Starting);

                pid_t new_pid = -1;
                if (fork_live_worker(idx, resume_ino, resume_off, new_pid)) {
                    if (out_is_child) {
                        return;
                    }
                    child_pids[idx] = new_pid;
                    alive[idx] = true;
                    reaped[idx] = false;
                    ++alive_count;
                    ++restarts[idx];
                    panel_state.workers[idx].pid = new_pid;
                    panel_state.workers[idx].state = WorkerState::Running;
                    panel_state.workers[idx].term_signal = 0;
                    panel_state.workers[idx].restarts = restarts[idx];
                    panel_state.status_banner =
                        "Trabajador " + std::to_string(idx) +
                        " relanzado (PID=" + std::to_string(new_pid) +
                        ", offset=" + std::to_string(resume_off) + ")";
                    if (!tui_opened) {
                        std::cout << "[coordinador] Trabajador " << idx
                                  << " (PID caido=" << pid << ", senal=" << WTERMSIG(wstatus)
                                  << ") relanzado (PID=" << new_pid
                                  << ", offset=" << resume_off
                                  << ", relanzamientos=" << restarts[idx] << ").\n"
                                  << std::flush;
                    }
                    return;
                }
            }

            panel_state.workers[idx].state = WorkerState::Dead;
            panel_state.workers[idx].term_signal = WTERMSIG(wstatus);
            panel_state.status_banner =
                "ALERTA: Trabajador " + std::to_string(idx) +
                " (PID=" + std::to_string(pid) + ") murio por senal " +
                std::to_string(WTERMSIG(wstatus));
            if (!tui_opened) {
                std::cout << "[coordinador] ALERTA: Trabajador " << idx
                          << " (PID=" << pid << ") terminado por senal "
                          << WTERMSIG(wstatus) << ".\n" << std::flush;
            }
            any_worker_crashed = true;
        } else if (!WIFEXITED(wstatus) || WEXITSTATUS(wstatus) != 0) {
            panel_state.workers[idx].state = WorkerState::Error;
            panel_state.status_banner =
                "ALERTA: Trabajador " + std::to_string(idx) + " finalizo con error";
            if (!tui_opened) {
                std::cout << "[coordinador] ALERTA: Trabajador " << idx
                          << " (PID=" << pid << ") finalizo con error.\n" << std::flush;
            }
            any_worker_crashed = true;
        } else {
            panel_state.workers[idx].state = WorkerState::Finished;
        }
    };

    auto reap_nonblocking = [&](bool& force_render) {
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
                    if (out_is_child) {
                        return;
                    }
                    force_render = true;
                    break;
                }
            }
        }
    };

    auto drain_status_pipe = [&](bool& force_render) {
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
                panel_state.workers[msg.worker_index].rotations =
                    saved_rotations[msg.worker_index] + static_cast<uint64_t>(msg.exit_code);
                panel_state.status_banner =
                    "Rotacion en '" + files[msg.worker_index] +
                    "' (total=" + std::to_string(panel_state.workers[msg.worker_index].rotations) + ")";
                if (!tui_opened) {
                    std::cout << "[coordinador] Rotacion detectada en '"
                              << files[msg.worker_index] << "' (PID=" << msg.pid
                              << ", total=" << msg.exit_code << ").\n" << std::flush;
                }
                force_render = true;
            } else if (msg.event == StatusEvent::Error && msg.worker_index < nworkers) {
                panel_state.workers[msg.worker_index].state = WorkerState::Error;
                if (!tui_opened) {
                    std::cout << "[coordinador] Trabajador " << msg.worker_index
                              << " (PID=" << msg.pid << ") reporto error.\n" << std::flush;
                }
                any_worker_crashed = true;
                force_render = true;
            }
        }
    };

    while (!stop_requested && (tui_opened || alive_count > 0)) {
        const auto now = std::chrono::steady_clock::now();
        if (duration_sec > 0) {
            const double elapsed = std::chrono::duration<double>(now - t_start).count();
            if (elapsed >= static_cast<double>(duration_sec)) {
                break;
            }
        }

        const int base_tick = tui_opened ? 250 : 500;
        int timeout_ms = base_tick;
        if (duration_sec > 0) {
            const auto deadline = t_start + std::chrono::seconds(duration_sec);
            const auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            timeout_ms = static_cast<int>(std::clamp<long long>(rem_ms, 20, base_tick));
        }

        struct pollfd pfds[3]{};
        nfds_t nfds = 0;
        int pipe_idx = -1;

        if (sigs.read_fd() >= 0) {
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
        if (tui_opened) {
            pfds[nfds].fd = STDIN_FILENO;
            pfds[nfds].events = POLLIN;
            ++nfds;
        }

        int pr = ::poll(pfds, nfds, timeout_ms);
        if (pr < 0 && errno != EINTR) {
            if (!tui_opened) {
                std::perror("poll(coordinator)");
            }
            break;
        }

        bool force_render = false;
        bool chld = false;
        sigs.drain_signals(stop_requested, chld);
        if (chld) {
            reap_nonblocking(force_render);
            if (out_is_child) {
                return (out_child_exit == 0);
            }
        }

        if (pipe_idx >= 0 && (pfds[pipe_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            drain_status_pipe(force_render);
        }

        if (tui_opened) {
            PanelAction act = PanelAction::None;
            while ((act = panel.poll_key()) != PanelAction::None) {
                if (act == PanelAction::Quit) {
                    stop_requested = true;
                    break;
                } else if (act == PanelAction::TogglePause) {
                    panel_state.paused = !panel_state.paused;
                    panel_state.status_banner = panel_state.paused
                        ? "Vista pausada (pulsa p para reanudar)"
                        : "Vista reanudada";
                    force_render = true;
                } else if (act == PanelAction::ExportCsv) {
                    if (!panel_state.paused) {
                        Metrics snap_m;
                        IoStats snap_st;
                        uint64_t rots = 0;
                        bool hv = false;
                        merge_live_with_saved(
                            snap_m, snap_st, rots, hv, &panel_state.workers);
                        if (hv) {
                            snap_st.elapsed_sec = panel_state.elapsed_sec;
                            panel_state.metrics = std::move(snap_m);
                            panel_state.stats = snap_st;
                            panel_state.total_rotations = rots;
                        }
                    }
                    const std::string target =
                        csv_export_path.empty() ? std::string("output/logpulse_export.csv") : csv_export_path;
                    if (export_metrics_csv(target, panel_state.metrics, panel_state.stats)) {
                        panel_state.status_banner = "CSV exportado en " + target;
                    } else {
                        panel_state.status_banner = "Error exportando CSV en " + target;
                    }
                    force_render = true;
                } else if (act == PanelAction::Resize) {
                    force_render = true;
                }
            }
        }

        const auto after = std::chrono::steady_clock::now();
        const long long render_interval_ms = tui_opened ? 250 : 1000;
        if (force_render ||
            std::chrono::duration_cast<std::chrono::milliseconds>(after - last_report).count() >= render_interval_ms) {
            const double cur_elapsed = std::chrono::duration<double>(after - t_start).count();
            if (!panel_state.paused) {
                Metrics snap_m;
                IoStats snap_st;
                uint64_t total_rots = 0;
                bool had_valid = false;
                merge_live_with_saved(
                    snap_m, snap_st, total_rots, had_valid, &panel_state.workers);
                panel_state.elapsed_sec = cur_elapsed;
                if (had_valid) {
                    snap_st.elapsed_sec = cur_elapsed;
                    panel_state.metrics = std::move(snap_m);
                    panel_state.stats = snap_st;
                    panel_state.total_rotations = total_rots;
                    if (!tui_opened) {
                        print_live_status_line(
                            panel_state.metrics,
                            panel_state.stats,
                            total_rots,
                            alive_count,
                            static_cast<int>(nworkers));
                    }
                }
            } else {
                panel_state.elapsed_sec = cur_elapsed;
            }
            if (tui_opened) {
                panel.render(panel_state);
            }
            last_report = after;
        }
    }

    stop_requested = true;
    panel.close();

    // Signal all live workers to drain and shut down cleanly
    if (stop_read_fd >= 0) {
        ::close(stop_read_fd);
        stop_read_fd = -1;
    }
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

    if (status_write_fd >= 0) {
        ::close(status_write_fd);
        status_write_fd = -1;
    }
    bool ignored_force = false;
    drain_status_pipe(ignored_force);
    if (status_read_fd >= 0) {
        ::close(status_read_fd);
        status_read_fd = -1;
    }

    uint64_t final_rots = 0;
    bool had_valid = false;
    merge_live_with_saved(out_metrics, out_stats, final_rots, had_valid, nullptr);

    const auto t_end = std::chrono::steady_clock::now();
    out_stats.elapsed_sec = std::chrono::duration<double>(t_end - t_start).count();

    sigs.restore();
    shm.cleanup();

    return !any_worker_crashed;
}

}  // namespace logpulse
