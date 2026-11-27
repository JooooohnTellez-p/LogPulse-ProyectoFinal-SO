#include "tui.hpp"

#include "metrics.hpp"

#include <algorithm>
#include <iomanip>
#include <ncurses.h>
#include <sstream>
#include <unistd.h>

namespace logpulse {

namespace {

void draw_line(int y, int x, int max_w, int rows, int cols, const std::string& text) {
    if (y < 0 || y >= rows || x < 0 || x >= cols || max_w <= 0) {
        return;
    }
    const int avail = std::min(max_w, cols - x);
    if (avail <= 0) {
        return;
    }
    mvaddnstr(y, x, text.c_str(), avail);
}

void draw_hr(int y, int rows, int cols) {
    if (y < 0 || y >= rows || cols <= 0) {
        return;
    }
    std::string line(static_cast<size_t>(cols), '-');
    mvaddnstr(y, 0, line.c_str(), cols);
}

std::string worker_state_label(const WorkerDisplayInfo& w) {
    switch (w.state) {
        case WorkerState::Starting:
            return "INICIANDO";
        case WorkerState::Running:
            return "ACTIVO";
        case WorkerState::Finished:
            return "FINALIZADO";
        case WorkerState::Dead: {
            std::ostringstream oss;
            oss << "CAIDO (sig " << w.term_signal << ")";
            return oss.str();
        }
        case WorkerState::Error:
            return "ERROR";
    }
    return "DESCONOCIDO";
}

std::string shorten_path(const std::string& path, size_t max_len) {
    if (path.size() <= max_len || max_len < 4) {
        return path;
    }
    return "..." + path.substr(path.size() - (max_len - 3));
}

}  // namespace

NcursesPanel::~NcursesPanel() {
    close();
}

bool NcursesPanel::open() {
    if (open_) {
        return true;
    }
    if (initscr() == nullptr) {
        return false;
    }
    cbreak();
    noecho();
    curs_set(0);
    keypad(stdscr, TRUE);
    nodelay(stdscr, TRUE);

    has_colors_ = (has_colors() == TRUE);
    if (has_colors_) {
        start_color();
        use_default_colors();
        init_pair(1, COLOR_CYAN, -1);
        init_pair(2, COLOR_GREEN, -1);
        init_pair(3, COLOR_YELLOW, -1);
        init_pair(4, COLOR_RED, -1);
    }

    open_ = true;
    owner_pid_ = ::getpid();
    return true;
}

void NcursesPanel::close() {
    if (open_) {
        if (owner_pid_ > 0 && ::getpid() == owner_pid_) {
            endwin();
        }
        open_ = false;
        owner_pid_ = -1;
    }
}

PanelAction NcursesPanel::poll_key() {
    if (!open_) {
        return PanelAction::None;
    }
    const int ch = getch();
    if (ch == ERR) {
        return PanelAction::None;
    }
    if (ch == 'q' || ch == 'Q') {
        return PanelAction::Quit;
    }
    if (ch == 'p' || ch == 'P') {
        return PanelAction::TogglePause;
    }
    if (ch == 'e' || ch == 'E') {
        return PanelAction::ExportCsv;
    }
    if (ch == KEY_RESIZE) {
        return PanelAction::Resize;
    }
    return PanelAction::None;
}

void NcursesPanel::render(const PanelState& state) {
    if (!open_) {
        return;
    }

    int rows = 0;
    int cols = 0;
    getmaxyx(stdscr, rows, cols);
    if (rows <= 0 || cols <= 0) {
        return;
    }

    erase();

    const char* status_str = state.paused ? "PAUSADO" : (state.finished ? "FINALIZADO" : "ACTIVO");
    const int status_pair = state.paused ? 3 : (state.finished ? 1 : 2);

    // Header
    {
        std::ostringstream hdr;
        hdr << std::fixed << std::setprecision(2)
            << " LogPulse | " << state.mode_label
            << " | Hilos/trabajador: " << state.threads
            << " | Estado: " << status_str
            << " | Tiempo: " << state.elapsed_sec << " s";
        if (has_colors_) {
            attron(COLOR_PAIR(status_pair) | A_BOLD);
        } else {
            attron(A_BOLD);
        }
        draw_line(0, 0, cols, rows, cols, hdr.str());
        if (has_colors_) {
            attroff(COLOR_PAIR(status_pair) | A_BOLD);
        } else {
            attroff(A_BOLD);
        }
    }

    draw_hr(1, rows, cols);

    const Metrics& m = state.metrics;
    const IoStats& st = state.stats;
    const double rps = (state.elapsed_sec > 0.0)
        ? (static_cast<double>(m.valid_requests) / state.elapsed_sec)
        : 0.0;
    const double mib = static_cast<double>(m.total_bytes) / (1024.0 * 1024.0);

    // Summary rows 2..4
    {
        std::ostringstream r2;
        r2 << std::fixed << std::setprecision(1)
           << " Peticiones: " << m.valid_requests
           << " (Lineas: " << m.total_lines << ")"
           << " | RPS: " << rps
           << " | Mal formadas: " << m.malformed_lines
           << " | Sin tiempo: " << m.lines_without_time
           << " | Datos: " << std::setprecision(2) << mib << " MiB";
        draw_line(2, 0, cols, rows, cols, r2.str());

        std::ostringstream r3;
        r3 << " HTTP: 2xx=" << m.status_2xx
           << "  3xx=" << m.status_3xx
           << "  4xx=" << m.status_4xx
           << "  5xx=" << m.status_5xx
           << " | Rotaciones: " << state.total_rotations;
        draw_line(3, 0, cols, rows, cols, r3.str());

        std::ostringstream r4;
        r4 << " Memoria/SO: ru_minflt=" << st.minor_faults
           << "  ru_majflt=" << st.major_faults
           << "  VmRSS=" << st.vmrss_after_kb << " KB"
           << "  VmHWM=" << st.vmhwm_kb << " KB";
        draw_line(4, 0, cols, rows, cols, r4.str());
    }

    draw_hr(5, rows, cols);

    // Workers section
    int y = 6;
    const int footer_top = std::max(0, rows - 2);
    if (y < footer_top) {
        if (has_colors_) {
            attron(COLOR_PAIR(1) | A_BOLD);
        }
        draw_line(y++, 0, cols, rows, cols, " Trabajadores (procesos hijos):");
        if (has_colors_) {
            attroff(COLOR_PAIR(1) | A_BOLD);
        }
        for (size_t i = 0; i < state.workers.size() && y < footer_top; ++i) {
            const auto& w = state.workers[i];
            std::ostringstream wline;
            wline << "  [" << w.index << "] PID=" << std::setw(6) << w.pid
                  << " | " << std::left << std::setw(24) << shorten_path(w.file, 24)
                  << " | " << std::setw(14) << worker_state_label(w)
                  << " | Rots=" << std::right << std::setw(2) << w.rotations
                  << " | Rel=" << std::setw(2) << w.restarts
                  << " | Lineas=" << w.lines;
            int wpair = 0;
            if (w.state == WorkerState::Dead || w.state == WorkerState::Error) {
                wpair = 4;
            } else if (w.state == WorkerState::Running) {
                wpair = 2;
            }
            if (has_colors_ && wpair > 0) {
                attron(COLOR_PAIR(wpair) | (wpair == 4 ? A_BOLD : 0));
            }
            draw_line(y++, 0, cols, rows, cols, wline.str());
            if (has_colors_ && wpair > 0) {
                attroff(COLOR_PAIR(wpair) | (wpair == 4 ? A_BOLD : 0));
            }
        }
    }

    if (y < footer_top) {
        draw_hr(y++, rows, cols);
    }

    // Rankings section
    const auto top_ips = compute_top_ips(m, 10);
    const auto top_urls = compute_top_urls(m, 10);
    const auto top_slow = compute_top_slow_urls(m, 10);

    if (y < footer_top) {
        if (cols >= 108) {
            const int col_w = cols / 3;
            const int x0 = 1;
            const int x1 = col_w + 1;
            const int x2 = 2 * col_w + 1;

            if (has_colors_) {
                attron(COLOR_PAIR(1) | A_BOLD);
            }
            draw_line(y, x0, col_w - 2, rows, cols, "Top 10 IPs");
            draw_line(y, x1, col_w - 2, rows, cols, "Top 10 URLs");
            draw_line(y, x2, cols - x2, rows, cols, "Top 10 URLs lentas (prom)");
            if (has_colors_) {
                attroff(COLOR_PAIR(1) | A_BOLD);
            }
            ++y;

            for (size_t i = 0; i < 10 && y < footer_top; ++i, ++y) {
                if (i < top_ips.size()) {
                    std::ostringstream s;
                    s << std::setw(2) << (i + 1) << ". "
                      << std::left << std::setw(16) << shorten_path(top_ips[i].ip, 16)
                      << " " << top_ips[i].count;
                    draw_line(y, x0, col_w - 2, rows, cols, s.str());
                }
                if (i < top_urls.size()) {
                    std::ostringstream s;
                    s << std::setw(2) << (i + 1) << ". "
                      << std::left << std::setw(20) << shorten_path(top_urls[i].url, 20)
                      << " " << top_urls[i].count;
                    draw_line(y, x1, col_w - 2, rows, cols, s.str());
                }
                if (i < top_slow.size()) {
                    std::ostringstream s;
                    s << std::setw(2) << (i + 1) << ". "
                      << std::left << std::setw(20) << shorten_path(top_slow[i].url, 20)
                      << " " << std::fixed << std::setprecision(3) << top_slow[i].avg_time << "s";
                    draw_line(y, x2, cols - x2, rows, cols, s.str());
                }
            }
        } else {
            if (has_colors_) {
                attron(COLOR_PAIR(1) | A_BOLD);
            }
            draw_line(y++, 1, cols - 1, rows, cols, "Top IPs / URLs / Lentas:");
            if (has_colors_) {
                attroff(COLOR_PAIR(1) | A_BOLD);
            }
            for (size_t i = 0; i < 5 && i < top_ips.size() && y < footer_top; ++i) {
                std::ostringstream s;
                s << " IP " << (i + 1) << ": " << top_ips[i].ip << " (" << top_ips[i].count << ")";
                draw_line(y++, 1, cols - 1, rows, cols, s.str());
            }
            for (size_t i = 0; i < 5 && i < top_urls.size() && y < footer_top; ++i) {
                std::ostringstream s;
                s << " URL " << (i + 1) << ": " << top_urls[i].url << " (" << top_urls[i].count << ")";
                draw_line(y++, 1, cols - 1, rows, cols, s.str());
            }
            for (size_t i = 0; i < 5 && i < top_slow.size() && y < footer_top; ++i) {
                std::ostringstream s;
                s << std::fixed << std::setprecision(3)
                  << " Lenta " << (i + 1) << ": " << top_slow[i].url
                  << " (" << top_slow[i].avg_time << " s)";
                draw_line(y++, 1, cols - 1, rows, cols, s.str());
            }
        }
    }

    // Footer
    if (rows >= 2) {
        draw_hr(rows - 2, rows, cols);
    }
    std::string footer = " [q] Salir  [p] Pausar/Reanudar  [e] Exportar CSV";
    if (!state.status_banner.empty()) {
        footer += " | " + state.status_banner;
    }
    if (has_colors_) {
        attron(COLOR_PAIR(3) | A_BOLD);
    } else {
        attron(A_BOLD);
    }
    draw_line(rows - 1, 0, cols, rows, cols, footer);
    if (has_colors_) {
        attroff(COLOR_PAIR(3) | A_BOLD);
    } else {
        attroff(A_BOLD);
    }

    refresh();
}

}  // namespace logpulse
