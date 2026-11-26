#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <iostream>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

volatile std::sig_atomic_t g_stop_requested = 0;
volatile std::sig_atomic_t g_rotate_requested = 0;

void handle_signal(int /*sig*/) {
    g_stop_requested = 1;
}

void handle_rotate_signal(int /*sig*/) {
    g_rotate_requested = 1;
}

bool write_all(int fd, const char* data, size_t len) {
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

void append_uint(std::string& out, uint64_t value) {
    char buf[32];
    auto res = std::to_chars(buf, buf + sizeof(buf), value);
    out.append(buf, static_cast<size_t>(res.ptr - buf));
}

void append_two_digits(std::string& out, int val) {
    out.push_back(static_cast<char>('0' + (val / 10) % 10));
    out.push_back(static_cast<char>('0' + (val % 10)));
}

void append_three_digits(std::string& out, uint32_t val) {
    out.push_back(static_cast<char>('0' + (val / 100) % 10));
    out.push_back(static_cast<char>('0' + (val / 10) % 10));
    out.push_back(static_cast<char>('0' + (val % 10)));
}

void append_millis_as_sec(std::string& out, uint32_t ms) {
    append_uint(out, ms / 1000U);
    out.push_back('.');
    append_three_digits(out, ms % 1000U);
}

struct EndpointSpec {
    const char* path;
    uint32_t min_ms;
    uint32_t max_ms;
    int weight;
    bool has_query;
};

struct GeneratorConfig {
    std::string output_path = "data/access_1m.log";
    uint64_t num_lines = 1000000;
    double rate_lps = 0.0;
    bool rotate = false;
    bool append = false;
    uint64_t rotate_every = 5000;
    double malformed_pct = 0.5;
    double no_time_pct = 0.5;
    uint64_t seed = 20261122ULL;
};

void print_usage(const char* prog) {
    std::cout << "Uso: " << prog << " [opciones]\n"
              << "Opciones:\n"
              << "  -o <archivo>          Archivo de salida (defecto: data/access_1m.log)\n"
              << "  -n <lineas>           Cantidad de lineas a generar, 0 = continuo (defecto: 1000000)\n"
              << "  -r <rate>             Tasa en lineas por segundo, 0 = maxima velocidad (defecto: 0)\n"
              << "  --rotar [cada_N]      Rotar archivo via rename() cada N lineas (defecto: 5000)\n"
              << "  --append              Abrir archivo existente en modo append sin truncar\n"
              << "  --malformed-pct <p>   Porcentaje de lineas mal formadas (defecto: 0.5)\n"
              << "  --no-time-pct <p>     Porcentaje de lineas sin tiempo final (defecto: 0.5)\n"
              << "  --seed <n>            Semilla PRNG (defecto: 20261122)\n"
              << "  -h, --help            Mostrar esta ayuda\n";
}

bool is_unsigned_int(const char* s) {
    if (!s || *s == '\0') {
        return false;
    }
    for (const char* p = s; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') {
            return false;
        }
    }
    return true;
}

bool parse_args(int argc, char* argv[], GeneratorConfig& cfg, bool& show_help) {
    show_help = false;
    for (int i = 1; i < argc; ++i) {
        std::string_view arg(argv[i]);
        if (arg == "-h" || arg == "--help") {
            show_help = true;
            return true;
        } else if (arg == "-o") {
            if (i + 1 >= argc) {
                std::cerr << "Error: -o requiere una ruta de archivo.\n";
                return false;
            }
            cfg.output_path = argv[++i];
        } else if (arg == "-n") {
            if (i + 1 >= argc) {
                std::cerr << "Error: -n requiere un numero entero >= 0.\n";
                return false;
            }
            char* end = nullptr;
            unsigned long long v = std::strtoull(argv[++i], &end, 10);
            if (end == argv[i] || *end != '\0') {
                std::cerr << "Error: valor invalido para -n.\n";
                return false;
            }
            cfg.num_lines = static_cast<uint64_t>(v);
        } else if (arg == "-r") {
            if (i + 1 >= argc) {
                std::cerr << "Error: -r requiere un numero >= 0.\n";
                return false;
            }
            char* end = nullptr;
            double r = std::strtod(argv[++i], &end);
            if (end == argv[i] || *end != '\0' || r < 0.0) {
                std::cerr << "Error: valor invalido para -r.\n";
                return false;
            }
            cfg.rate_lps = r;
        } else if (arg == "--rotar") {
            cfg.rotate = true;
            if (i + 1 < argc && is_unsigned_int(argv[i + 1])) {
                uint64_t every = std::strtoull(argv[++i], nullptr, 10);
                if (every == 0) {
                    std::cerr << "Error: --rotar cada_N debe ser >= 1.\n";
                    return false;
                }
                cfg.rotate_every = every;
            }
        } else if (arg == "--append") {
            cfg.append = true;
        } else if (arg == "--malformed-pct") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --malformed-pct requiere un valor.\n";
                return false;
            }
            char* end = nullptr;
            double v = std::strtod(argv[++i], &end);
            if (end == argv[i] || *end != '\0' || v < 0.0 || v > 100.0) {
                std::cerr << "Error: --malformed-pct debe estar entre 0 y 100.\n";
                return false;
            }
            cfg.malformed_pct = v;
        } else if (arg == "--no-time-pct") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --no-time-pct requiere un valor.\n";
                return false;
            }
            char* end = nullptr;
            double v = std::strtod(argv[++i], &end);
            if (end == argv[i] || *end != '\0' || v < 0.0 || v > 100.0) {
                std::cerr << "Error: --no-time-pct debe estar entre 0 y 100.\n";
                return false;
            }
            cfg.no_time_pct = v;
        } else if (arg == "--seed") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --seed requiere un entero.\n";
                return false;
            }
            char* end = nullptr;
            unsigned long long s = std::strtoull(argv[++i], &end, 10);
            if (end == argv[i] || *end != '\0') {
                std::cerr << "Error: valor invalido para --seed.\n";
                return false;
            }
            cfg.seed = static_cast<uint64_t>(s);
        } else {
            std::cerr << "Error: opcion desconocida '" << arg << "'.\n";
            return false;
        }
    }
    return true;
}

std::vector<std::string> build_ip_pool() {
    std::vector<std::string> ips;
    ips.reserve(150);
    // Heavy-hitter top IPs first
    const char* heavy[] = {
        "192.168.10.24", "10.0.4.15",    "172.16.8.101", "181.53.14.9",  "200.21.84.12",
        "192.168.1.50",  "10.12.0.88",   "186.84.19.77", "45.77.120.34", "190.24.112.5",
        "192.168.10.99", "10.0.4.22",    "172.16.9.14",  "181.49.201.3", "201.184.33.60"
    };
    for (const char* ip : heavy) {
        ips.emplace_back(ip);
    }
    for (int i = 15; i < 150; ++i) {
        int a = (i % 3 == 0) ? 192 : ((i % 3 == 1) ? 10 : 172);
        int b = (a == 192) ? 168 : (16 + (i % 12));
        int c = (i * 7) % 250 + 1;
        int d = (i * 13) % 250 + 1;
        ips.push_back(std::to_string(a) + "." + std::to_string(b) + "." +
                      std::to_string(c) + "." + std::to_string(d));
    }
    return ips;
}

int open_output_file(const std::string& path, bool append) {
    const int flags = O_WRONLY | O_CREAT | (append ? O_APPEND : O_TRUNC);
    int fd = ::open(path.c_str(), flags, 0644);
    if (fd < 0) {
        std::perror(("open(" + path + ")").c_str());
    }
    return fd;
}

}  // namespace

int main(int argc, char* argv[]) {
    GeneratorConfig cfg;
    bool show_help = false;
    if (!parse_args(argc, argv, cfg, show_help)) {
        print_usage(argv[0]);
        return 1;
    }
    if (show_help) {
        print_usage(argv[0]);
        return 0;
    }

    struct sigaction sa {};
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);

    struct sigaction sa_usr1 {};
    sa_usr1.sa_handler = handle_rotate_signal;
    sigemptyset(&sa_usr1.sa_mask);
    sigaction(SIGUSR1, &sa_usr1, nullptr);

    std::error_code ec;
    std::filesystem::path out_fs_path(cfg.output_path);
    if (out_fs_path.has_parent_path()) {
        std::filesystem::create_directories(out_fs_path.parent_path(), ec);
        if (ec) {
            std::cerr << "Error creando directorio padre: " << ec.message() << "\n";
            return 1;
        }
    }

    int fd = open_output_file(cfg.output_path, cfg.append);
    if (fd < 0) {
        return 1;
    }

    const std::vector<std::string> ips = build_ip_pool();
    std::vector<int> ip_weights(ips.size(), 1);
    for (size_t i = 0; i < 15 && i < ip_weights.size(); ++i) {
        ip_weights[i] = static_cast<int>(40 - i * 2);
    }

    const std::vector<EndpointSpec> endpoints = {
        {"/api/notas",               20,   95,  140, true},
        {"/api/usuarios",            15,   75,  110, true},
        {"/index.html",               2,   12,  130, false},
        {"/static/app.js",            3,   18,  100, true},
        {"/static/styles.css",        2,   10,   95, false},
        {"/api/login",               40,  160,   80, false},
        {"/api/cursos",              18,   85,   75, true},
        {"/api/matricula",           90,  310,   60, true},
        {"/api/reportes/pesado",    520, 1450,   25, true},
        {"/api/exportar/csv",       410, 1120,   20, true},
        {"/api/auditoria/consulta", 340,  890,   18, true},
        {"/api/analitica/resumen",  280,  760,   22, true},
        {"/api/pagos/procesar",     210,  640,   24, false},
        {"/api/busqueda",           150,  510,   35, true},
        {"/api/perfil/avatar",       80,  390,   30, true},
        {"/api/notificaciones",      35,  190,   45, true},
        {"/api/horarios",            25,  140,   50, true},
        {"/api/biblioteca/buscar",  130,  460,   28, true},
        {"/api/certificados",       260,  710,   15, true},
        {"/api/dashboard/metricas", 190,  540,   30, true},
        {"/health",                   1,    5,   70, false},
        {"/favicon.ico",              1,    4,   65, false},
        {"/api/docs",                 5,   25,   40, false},
        {"/api/carreras",            12,   48,   38, false},
        {"/api/profesores",          22,   90,   32, true},
        {"/api/calificaciones",      65,  240,   42, true},
        {"/api/evaluaciones",        55,  220,   36, true},
        {"/api/foros/hilos",         45,  175,   34, true},
        {"/api/mensajes",            30,  130,   38, true},
        {"/api/archivos/descarga",  310,  840,   16, true},
        {"/api/backup/estado",      480, 1280,   10, false},
        {"/api/sincronizar",        240,  620,   18, false},
        {"/static/logo.png",          2,    9,   55, false},
        {"/robots.txt",               1,    3,   20, false},
        {"/api/configuracion",       15,   60,   25, false},
        {"/api/sesiones/activas",    40,  150,   22, false},
        {"/api/logs/stream",        170,  490,   14, true},
        {"/api/estadisticas",       115,  380,   26, true},
        {"/admin/panel",             95,  330,   12, false},
        {"/admin/estado",           145,  420,   10, false}
    };

    std::vector<int> ep_weights;
    ep_weights.reserve(endpoints.size());
    for (const auto& ep : endpoints) {
        ep_weights.push_back(ep.weight);
    }

    const char* methods[] = {"GET", "GET", "GET", "GET", "POST", "PUT", "DELETE"};
    const char* user_agents[] = {
        "Mozilla/5.0",
        "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36",
        "curl/8.5.0",
        "LogPulseProbe/1.0",
        "PostmanRuntime/7.39.0"
    };
    const char* referers[] = {
        "-",
        "https://portal.udistrital.edu.co/",
        "https://portal.udistrital.edu.co/notas",
        "https://aula.udistrital.edu.co/curso"
    };
    const char* malformed_samples[] = {
        "CORRUPTED_RAW_LINE_WITHOUT_HTTP_FIELDS",
        "192.168.10.24 - - [09/Nov/2026:14:03:51 -0500] \"BROKEN_REQUEST\" 200 100",
        "10.0.0.1 - - [invalid_timestamp \"GET /api/notas HTTP/1.1\" 200 512 \"-\" \"curl/8.0\" 0.012",
        "172.16.1.5 - - [09/Nov/2026:14:03:51 -0500] \"GET /ok HTTP/1.1\" ABC 123 \"-\" \"Mozilla/5.0\" 0.020",
        "999.invalid - - [09/Nov/2026:14:03:51 -0500] \"GET /x HTTP/1.1\" 999 -10 \"-\" \"-\""
    };

    std::mt19937_64 rng(cfg.seed);
    std::discrete_distribution<size_t> ip_dist(ip_weights.begin(), ip_weights.end());
    std::discrete_distribution<size_t> ep_dist(ep_weights.begin(), ep_weights.end());
    std::uniform_int_distribution<size_t> method_dist(0, 6);
    std::uniform_int_distribution<size_t> ua_dist(0, 4);
    std::uniform_int_distribution<size_t> ref_dist(0, 3);
    std::uniform_int_distribution<size_t> mal_dist(0, 4);
    std::uniform_int_distribution<int> status_roll_dist(1, 1000);
    std::uniform_int_distribution<uint64_t> bytes_dist(128, 65536);
    std::uniform_int_distribution<int> query_id_dist(1, 500);
    std::uniform_int_distribution<int> query_page_dist(1, 20);
    std::uniform_real_distribution<double> pct_dist(0.0, 100.0);

    constexpr size_t kFlushThreshold = 1U << 20;  // 1 MiB write buffer
    std::string out_buf;
    out_buf.reserve(kFlushThreshold + 4096);

    uint64_t generated = 0;
    uint64_t since_rotate = 0;
    uint64_t rotations = 0;
    uint64_t malformed_count = 0;

    // Base synthetic clock starting at 09/Nov/2026:14:00:00 -0500
    uint64_t sim_seconds = 14ULL * 3600ULL;

    const auto start_wall = std::chrono::steady_clock::now();
    const bool infinite = (cfg.num_lines == 0);
    const std::string rotated_path = cfg.output_path + ".1";

    while (!g_stop_requested && (infinite || generated < cfg.num_lines)) {
        if (pct_dist(rng) < cfg.malformed_pct) {
            out_buf.append(malformed_samples[mal_dist(rng)]);
            out_buf.push_back('\n');
            ++malformed_count;
        } else {
            const std::string& ip = ips[ip_dist(rng)];
            const EndpointSpec& ep = endpoints[ep_dist(rng)];
            const char* method = methods[method_dist(rng)];

            uint64_t sec_of_day = (sim_seconds + (generated / 100ULL)) % 86400ULL;
            int hh = static_cast<int>(sec_of_day / 3600ULL);
            int mm = static_cast<int>((sec_of_day % 3600ULL) / 60ULL);
            int ss = static_cast<int>(sec_of_day % 60ULL);

            int roll = status_roll_dist(rng);
            int status = 200;
            if (roll <= 760) {
                status = (roll % 10 == 0) ? 201 : 200;
            } else if (roll <= 835) {
                status = (roll % 2 == 0) ? 301 : 304;
            } else if (roll <= 955) {
                status = (roll % 3 == 0) ? 401 : ((roll % 3 == 1) ? 404 : 403);
            } else {
                status = (roll % 2 == 0) ? 500 : 503;
            }

            uint64_t bytes = (status == 304) ? 0 : bytes_dist(rng);
            std::uniform_int_distribution<uint32_t> lat_dist(ep.min_ms, ep.max_ms);
            uint32_t resp_ms = lat_dist(rng);

            out_buf.append(ip);
            out_buf.append(" - - [09/Nov/2026:");
            append_two_digits(out_buf, hh);
            out_buf.push_back(':');
            append_two_digits(out_buf, mm);
            out_buf.push_back(':');
            append_two_digits(out_buf, ss);
            out_buf.append(" -0500] \"");
            out_buf.append(method);
            out_buf.push_back(' ');
            out_buf.append(ep.path);
            if (ep.has_query) {
                out_buf.append("?id=");
                append_uint(out_buf, static_cast<uint64_t>(query_id_dist(rng)));
                if ((generated & 3ULL) == 0ULL) {
                    out_buf.append("&page=");
                    append_uint(out_buf, static_cast<uint64_t>(query_page_dist(rng)));
                }
            }
            out_buf.append(" HTTP/1.1\" ");
            append_uint(out_buf, static_cast<uint64_t>(status));
            out_buf.push_back(' ');
            append_uint(out_buf, bytes);
            out_buf.append(" \"");
            out_buf.append(referers[ref_dist(rng)]);
            out_buf.append("\" \"");
            out_buf.append(user_agents[ua_dist(rng)]);
            out_buf.push_back('"');

            if (pct_dist(rng) >= cfg.no_time_pct) {
                out_buf.push_back(' ');
                append_millis_as_sec(out_buf, resp_ms);
            }
            out_buf.push_back('\n');
        }

        ++generated;
        ++since_rotate;

        // Flush either on buffer threshold or every line in rate-limited live mode
        if (out_buf.size() >= kFlushThreshold || cfg.rate_lps > 0.0) {
            if (!write_all(fd, out_buf.data(), out_buf.size())) {
                ::close(fd);
                return 1;
            }
            out_buf.clear();
        }

        if ((cfg.rotate && since_rotate >= cfg.rotate_every) || g_rotate_requested) {
            g_rotate_requested = 0;
            if (!out_buf.empty()) {
                if (!write_all(fd, out_buf.data(), out_buf.size())) {
                    ::close(fd);
                    return 1;
                }
                out_buf.clear();
            }
            ::close(fd);
            if (::rename(cfg.output_path.c_str(), rotated_path.c_str()) != 0) {
                std::perror("rename");
                return 1;
            }
            fd = open_output_file(cfg.output_path, false);
            if (fd < 0) {
                return 1;
            }
            since_rotate = 0;
            ++rotations;
        }

        if (cfg.rate_lps > 0.0 && (infinite || generated < cfg.num_lines)) {
            const auto target_ns = static_cast<int64_t>(
                (static_cast<double>(generated) / cfg.rate_lps) * 1e9);
            const auto target_tp = start_wall + std::chrono::nanoseconds(target_ns);
            const auto now = std::chrono::steady_clock::now();
            if (target_tp > now) {
                std::this_thread::sleep_until(target_tp);
            }
        }
    }

    if (!out_buf.empty()) {
        if (!write_all(fd, out_buf.data(), out_buf.size())) {
            ::close(fd);
            return 1;
        }
        out_buf.clear();
    }
    ::close(fd);

    const auto end_wall = std::chrono::steady_clock::now();
    const double elapsed = std::chrono::duration<double>(end_wall - start_wall).count();

    std::cout << "[loggen] Generadas " << generated << " lineas ("
              << malformed_count << " mal formadas) en " << cfg.output_path
              << " (" << elapsed << " s";
    if (cfg.rotate || rotations > 0) {
        std::cout << ", rotaciones: " << rotations;
    }
    std::cout << ")\n";

    return 0;
}
