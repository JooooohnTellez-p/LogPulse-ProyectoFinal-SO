#include "coordinator.hpp"
#include "instance_lock.hpp"
#include "metrics.hpp"
#include "types.hpp"
#include "worker.hpp"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

namespace {

using namespace logpulse;

void print_usage(const char* prog) {
    std::cout << "Uso: " << prog << " [-m lote|vivo] [-t N] [--io mmap|read|compare] [--multiproceso] [--relanzar] [--duracion S] [--no-tui] [--lock-file ruta] [--no-lock] [--csv ruta] archivo1 [archivo2 ...]\n"
              << "Opciones:\n"
              << "  -m <lote|vivo>           Modo de ejecucion (defecto: lote)\n"
              << "  -t <N>                   Numero de hilos parseadores por archivo, 1..16 (defecto: 4)\n"
              << "  --io <mmap|read|compare> Estrategia de lectura en modo lote (defecto: mmap)\n"
              << "  --multiproceso           Forzar coordinador fork() + SHM + pipe en modo lote\n"
              << "  --relanzar               Relanzar trabajador caido en modo vivo desde su ultimo offset\n"
              << "  --duracion <S>           Segundos maximos en modo vivo, 0 = hasta Ctrl+C/q (defecto: 0)\n"
              << "  --no-tui                 Desactivar panel ncurses e imprimir salida en texto plano\n"
              << "  --lock-file <ruta>       Archivo de bloqueo flock/PID (defecto: /tmp/logpulse.lock)\n"
              << "  --no-lock                Desactivar bloqueo de instancia unica\n"
              << "  --csv <archivo.csv>      Exportar metricas actuales a CSV\n"
              << "  -h, --help               Mostrar esta ayuda\n";
}

bool parse_int_range(const char* s, int min_v, int max_v, int& out) {
    if (!s || *s == '\0') {
        return false;
    }
    char* end = nullptr;
    long v = std::strtol(s, &end, 10);
    if (end == s || *end != '\0') {
        return false;
    }
    if (v < min_v || v > max_v) {
        return false;
    }
    out = static_cast<int>(v);
    return true;
}

bool parse_cli(int argc, char* argv[], CliOptions& opts, bool& show_help) {
    show_help = false;
    for (int i = 1; i < argc; ++i) {
        std::string_view arg(argv[i]);
        if (arg == "-h" || arg == "--help") {
            show_help = true;
            return true;
        } else if (arg == "-m") {
            if (i + 1 >= argc) {
                std::cerr << "Error: -m requiere 'lote' o 'vivo'.\n";
                return false;
            }
            std::string_view val(argv[++i]);
            if (val == "lote") {
                opts.run_mode = RunMode::Lote;
            } else if (val == "vivo") {
                opts.run_mode = RunMode::Vivo;
            } else {
                std::cerr << "Error: modo invalido '" << val << "' (use lote o vivo).\n";
                return false;
            }
        } else if (arg == "-t") {
            if (i + 1 >= argc) {
                std::cerr << "Error: -t requiere un entero entre 1 y 16.\n";
                return false;
            }
            if (!parse_int_range(argv[++i], 1, 16, opts.num_threads)) {
                std::cerr << "Error: -t debe ser un entero entre 1 y 16.\n";
                return false;
            }
        } else if (arg == "--io") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --io requiere mmap, read o compare.\n";
                return false;
            }
            std::string_view val(argv[++i]);
            if (val == "mmap") {
                opts.io_mode = IoMode::Mmap;
            } else if (val == "read") {
                opts.io_mode = IoMode::Read;
            } else if (val == "compare") {
                opts.io_mode = IoMode::Compare;
            } else {
                std::cerr << "Error: estrategia --io invalida '" << val << "'.\n";
                return false;
            }
        } else if (arg == "--multiproceso") {
            opts.multiprocess = true;
        } else if (arg == "--relanzar") {
            opts.auto_restart = true;
        } else if (arg == "--no-tui") {
            opts.no_tui = true;
        } else if (arg == "--no-lock") {
            opts.no_lock = true;
        } else if (arg == "--lock-file") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --lock-file requiere una ruta de archivo.\n";
                return false;
            }
            opts.lock_path = argv[++i];
        } else if (arg == "--duracion") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --duracion requiere segundos >= 0.\n";
                return false;
            }
            if (!parse_int_range(argv[++i], 0, 86400, opts.duration_sec)) {
                std::cerr << "Error: --duracion debe estar entre 0 y 86400.\n";
                return false;
            }
        } else if (arg == "--csv") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --csv requiere una ruta de archivo.\n";
                return false;
            }
            opts.csv_path = argv[++i];
        } else if (!arg.empty() && arg[0] == '-') {
            std::cerr << "Error: opcion desconocida '" << arg << "'.\n";
            return false;
        } else {
            opts.input_files.emplace_back(arg);
        }
    }

    if (opts.input_files.empty()) {
        std::cerr << "Error: debe especificar al menos un archivo de log.\n";
        return false;
    }
    return true;
}

bool analyze_files(const CliOptions& opts,
                   IoMode io_mode,
                   bool use_tui,
                   Metrics& total_metrics,
                   IoStats& total_stats,
                   bool& out_is_child,
                   int& out_child_exit) {
    out_is_child = false;
    out_child_exit = 0;

    if (use_tui || opts.multiprocess || opts.input_files.size() > 1) {
        return run_multiprocess_batch(
            opts.input_files,
            io_mode,
            opts.num_threads,
            use_tui,
            opts.csv_path,
            total_metrics,
            total_stats,
            out_is_child,
            out_child_exit);
    }

    total_metrics = Metrics{};
    total_stats = IoStats{};

    for (size_t i = 0; i < opts.input_files.size(); ++i) {
        Metrics file_metrics;
        IoStats file_stats;
        if (!run_batch_analysis(
                opts.input_files[i], io_mode, opts.num_threads, file_metrics, file_stats)) {
            std::cerr << "Error procesando archivo: " << opts.input_files[i] << "\n";
            return false;
        }

        merge_metrics(total_metrics, file_metrics);
        if (i == 0) {
            total_stats.vmrss_before_kb = file_stats.vmrss_before_kb;
        }
        total_stats.elapsed_sec += file_stats.elapsed_sec;
        total_stats.minor_faults += file_stats.minor_faults;
        total_stats.major_faults += file_stats.major_faults;
        total_stats.file_bytes += file_stats.file_bytes;
        total_stats.vmrss_after_kb = file_stats.vmrss_after_kb;
        total_stats.vmhwm_kb = std::max(total_stats.vmhwm_kb, file_stats.vmhwm_kb);
    }
    return true;
}

}  // namespace

int main(int argc, char* argv[]) {
    CliOptions opts;
    bool show_help = false;
    if (!parse_cli(argc, argv, opts, show_help)) {
        print_usage(argv[0]);
        return 1;
    }
    if (show_help) {
        print_usage(argv[0]);
        return 0;
    }

    InstanceLock instance_lock;
    if (!opts.no_lock) {
        pid_t existing_pid = 0;
        if (!instance_lock.acquire(opts.lock_path, existing_pid)) {
            std::cerr << "Error: ya existe otra instancia de LogPulse en ejecucion";
            if (existing_pid > 0) {
                std::cerr << " (PID=" << existing_pid << ")";
            }
            std::cerr << " usando '" << opts.lock_path << "'.\n";
            return 3;
        }
    }

    const bool tty_ok = (::isatty(STDIN_FILENO) == 1) && (::isatty(STDOUT_FILENO) == 1);
    const bool use_tui = !opts.no_tui && tty_ok && (opts.io_mode != IoMode::Compare);

    bool is_child = false;
    int child_exit = 0;

    if (opts.run_mode == RunMode::Vivo) {
        Metrics live_metrics;
        IoStats live_stats;
        bool ok = run_live_coordinator(
            opts.input_files,
            opts.num_threads,
            opts.duration_sec,
            use_tui,
            opts.auto_restart,
            opts.csv_path,
            live_metrics,
            live_stats,
            is_child,
            child_exit);
        if (is_child) {
            return child_exit;
        }

        if (!use_tui) {
            print_metrics_report(live_metrics, live_stats, "Modo En Vivo (inotify + SHM)", opts.num_threads);
        }
        if (!opts.csv_path.empty()) {
            if (!export_metrics_csv(opts.csv_path, live_metrics, live_stats)) {
                return 1;
            }
            if (!use_tui) {
                std::cout << "[logpulse] CSV exportado en: " << opts.csv_path << "\n";
            }
        }
        return ok ? 0 : 1;
    }

    if (opts.io_mode == IoMode::Compare) {
        Metrics mmap_metrics;
        IoStats mmap_stats;
        bool ok_mmap = analyze_files(
            opts, IoMode::Mmap, false, mmap_metrics, mmap_stats, is_child, child_exit);
        if (is_child) {
            return child_exit;
        }
        if (!ok_mmap) {
            return 1;
        }

        Metrics read_metrics;
        IoStats read_stats;
        bool ok_read = analyze_files(
            opts, IoMode::Read, false, read_metrics, read_stats, is_child, child_exit);
        if (is_child) {
            return child_exit;
        }
        if (!ok_read) {
            return 1;
        }

        print_metrics_report(mmap_metrics, mmap_stats, "Modo Lote (mmap)", opts.num_threads);
        print_io_comparison(mmap_metrics, mmap_stats, read_metrics, read_stats, opts.num_threads);

        if (!opts.csv_path.empty()) {
            if (!export_metrics_csv(opts.csv_path, mmap_metrics, mmap_stats)) {
                return 1;
            }
            std::cout << "[logpulse] CSV exportado en: " << opts.csv_path << "\n";
        }
        return 0;
    }

    Metrics metrics;
    IoStats stats;
    bool ok = analyze_files(opts, opts.io_mode, use_tui, metrics, stats, is_child, child_exit);
    if (is_child) {
        return child_exit;
    }
    if (!ok) {
        return 1;
    }

    if (!use_tui) {
        const std::string label =
            (opts.io_mode == IoMode::Mmap) ? "Modo Lote (mmap)" : "Modo Lote (read)";
        print_metrics_report(metrics, stats, label, opts.num_threads);
    }

    if (!opts.csv_path.empty()) {
        if (!export_metrics_csv(opts.csv_path, metrics, stats)) {
            return 1;
        }
        if (!use_tui) {
            std::cout << "[logpulse] CSV exportado en: " << opts.csv_path << "\n";
        }
    }

    return 0;
}
