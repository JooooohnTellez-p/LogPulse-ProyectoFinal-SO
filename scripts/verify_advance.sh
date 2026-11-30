#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT_DIR"

echo "=== [1/13] Compilacion limpia sin advertencias ==="
make clean
build_out="$(make 2>&1)"
echo "$build_out"
if echo "$build_out" | grep -qi "warning:"; then
    echo "ERROR: Se detectaron advertencias de compilacion."
    exit 1
fi

echo "=== [2/13] Generacion de 1 000 000 de lineas (make gen) ==="
make gen
line_count="$(wc -l < data/access_1m.log)"
echo "Lineas en data/access_1m.log: $line_count"
if [ "$line_count" -ne 1000000 ]; then
    echo "ERROR: Se esperaban 1000000 lineas, se obtuvieron $line_count"
    exit 1
fi

echo "=== [3/13] Modo lote 1M lineas + comparativa mmap vs read + CSV ==="
mkdir -p output
cmp_out="$(./logpulse -m lote -t 4 --no-lock --io compare --csv output/metrics_1m.csv data/access_1m.log)"
echo "$cmp_out"
echo "$cmp_out" | grep -q "Coincidencia exacta de metricas: SI"
[ -s output/metrics_1m.csv ]
grep -q "^summary,total_lines,1000000," output/metrics_1m.csv
grep -q "^top_ip," output/metrics_1m.csv
grep -q "^top_url," output/metrics_1m.csv
grep -q "^top_slow_url," output/metrics_1m.csv

echo "=== [4/13] Prueba de rotacion (loggen --rotar) y archivo vacio ==="
./loggen -o data/rot_test.log -n 1000 --rotar 400
[ -f data/rot_test.log ]
[ -f data/rot_test.log.1 ]
inode_cur="$(stat -c %i data/rot_test.log)"
inode_old="$(stat -c %i data/rot_test.log.1)"
if [ "$inode_cur" = "$inode_old" ]; then
    echo "ERROR: La rotacion no genero un inodo distinto."
    exit 1
fi
rm -f data/rot_test.log data/rot_test.log.1

: > data/empty_test.log
./logpulse -m lote -t 2 --no-tui --no-lock --io mmap data/empty_test.log >/dev/null
./logpulse -m lote -t 2 --no-tui --no-lock --io read data/empty_test.log >/dev/null
rm -f data/empty_test.log
echo "Rotacion (inodos $inode_old -> $inode_cur) y archivo vacio verificados OK."

echo "=== [5/13] ThreadSanitizer (-fsanitize=thread) ==="
make tsan
./loggen -o data/tsan_test.log -n 30000 >/dev/null
set +e
tsan_out="$(./logpulse_tsan -m lote -t 4 --no-tui --no-lock --io compare data/tsan_test.log 2>&1)"
tsan_rc=$?
set -e
if [ "$tsan_rc" -ne 0 ] && echo "$tsan_out" | grep -q "unexpected memory mapping"; then
    echo "[tsan] ASLR conflictivo detectado; ejecutando con setarch $(uname -m) -R..."
    setarch "$(uname -m)" -R ./logpulse_tsan -m lote -t 4 --no-tui --no-lock --io compare data/tsan_test.log >/dev/null
else
    echo "$tsan_out" >/dev/null
    if [ "$tsan_rc" -ne 0 ]; then
        echo "$tsan_out"
        exit "$tsan_rc"
    fi
fi
rm -f data/tsan_test.log
echo "ThreadSanitizer: 0 condiciones de carrera."

echo "=== [6/13] Valgrind (--leak-check=full, lote + vivo sin fugas) ==="
make valgrind
valgrind --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=all --error-exitcode=1 \
    ./loggen_dbg -o data/vg_test.log -n 10000 >/dev/null
valgrind --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=all --error-exitcode=1 \
    ./logpulse_dbg -m lote -t 4 --no-tui --no-lock --io mmap --csv output/vg_test.csv data/vg_test.log >/dev/null
valgrind --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=all --error-exitcode=1 \
    ./logpulse_dbg -m lote -t 4 --no-tui --no-lock --io read data/vg_test.log >/dev/null
valgrind --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=all --error-exitcode=1 \
    ./logpulse_dbg -m vivo -t 2 --no-tui --no-lock --duracion 1 data/vg_test.log >/dev/null
rm -f data/vg_test.log output/vg_test.csv
echo "Valgrind: 0 fugas y 0 errores en loggen, mmap+CSV, read y modo vivo."

echo "=== [7/13] Verificacion del informe tecnico PDF (10 a 15 paginas) ==="
[ -f Informe_Tecnico_LogPulse.pdf ]
pdf_pages="$(pdfinfo Informe_Tecnico_LogPulse.pdf | awk '/^Pages:/ {print $2}')"
echo "Paginas en Informe_Tecnico_LogPulse.pdf: $pdf_pages"
if [ "$pdf_pages" -lt 10 ] || [ "$pdf_pages" -gt 15 ]; then
    echo "ERROR: Informe_Tecnico_LogPulse.pdf debe tener entre 10 y 15 paginas."
    exit 1
fi

echo "=== [8/13] Coordinador multiproceso en lote (fork, waitpid, SHM, sem, pipe) ==="
./loggen -o data/mp_1.log -n 10000 --seed 101 >/dev/null
./loggen -o data/mp_2.log -n 10000 --seed 202 >/dev/null
./logpulse -m lote -t 2 --no-tui --no-lock --multiproceso --csv output/mp_test.csv data/mp_1.log data/mp_2.log >/dev/null
grep -q "^summary,total_lines,20000," output/mp_test.csv
[ -z "$(ls /dev/shm/logpulse_shm_* 2>/dev/null || true)" ]
valgrind --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=all --error-exitcode=1 \
    ./logpulse_dbg -m lote -t 2 --no-tui --no-lock --multiproceso data/mp_1.log data/mp_2.log >/dev/null
[ -z "$(ls /dev/shm/logpulse_shm_* 2>/dev/null || true)" ]
rm -f data/mp_1.log data/mp_2.log output/mp_test.csv
echo "Multiproceso IPC (20000 lineas), /dev/shm limpio y Valgrind padre+hijos sin fugas OK."

echo "=== [9/13] Modo en vivo: rotacion sin perdida de lineas y deteccion de kill -9 ==="
rm -f data/live_test.log data/live_test.log.1 output/live_test.csv
./logpulse -m vivo -t 2 --no-tui --no-lock --duracion 3 --csv output/live_test.csv data/live_test.log >/dev/null &
lp_pid=$!
sleep 0.3
./loggen -o data/live_test.log -n 1200 -r 900 --rotar 400 >/dev/null
wait "$lp_pid"
grep -q "^summary,total_lines,1200," output/live_test.csv
[ -z "$(ls /dev/shm/logpulse_shm_* 2>/dev/null || true)" ]
rm -f data/live_test.log data/live_test.log.1 output/live_test.csv

rm -f data/kill_test.log
: > data/kill_test.log
./logpulse -m vivo -t 2 --no-tui --no-lock --duracion 4 data/kill_test.log > output/kill_test.out 2>&1 &
lp_kill_pid=$!
worker_pid=""
for _ in $(seq 1 30); do
    worker_pid="$(pgrep -P "$lp_kill_pid" | head -n 1 || true)"
    if [ -n "$worker_pid" ]; then
        break
    fi
    sleep 0.05
done
if [ -z "$worker_pid" ]; then
    echo "ERROR: No se detecto proceso hijo trabajador para kill -9."
    cat output/kill_test.out
    exit 1
fi
kill -9 "$worker_pid"
set +e
wait "$lp_kill_pid"
kill_rc=$?
set -e
grep -q "ALERTA: Trabajador 0 (PID=$worker_pid) terminado por senal 9" output/kill_test.out
[ -z "$(ls /dev/shm/logpulse_shm_* 2>/dev/null || true)" ]
rm -f data/kill_test.log output/kill_test.out
echo "Modo vivo (1200/1200 lineas tras rotaciones, deteccion kill -9 -> rc=$kill_rc, /dev/shm limpio) OK."

echo "=== [10/13] Extension flock: bloqueo de instancia unica ==="
rm -f data/lock_test.log /tmp/logpulse_test.lock
: > data/lock_test.log
./logpulse -m vivo -t 2 --no-tui --duracion 2 --lock-file /tmp/logpulse_test.lock data/lock_test.log >/dev/null &
lock_pid=$!
for _ in $(seq 1 30); do
    [ -f /tmp/logpulse_test.lock ] && break
    sleep 0.05
done
set +e
./logpulse -m lote -t 1 --no-tui --lock-file /tmp/logpulse_test.lock data/lock_test.log >/dev/null 2>&1
dup_rc=$?
set -e
if [ "$dup_rc" -ne 3 ]; then
    echo "ERROR: Segunda instancia debia fallar con codigo 3, retorno $dup_rc"
    kill "$lock_pid" 2>/dev/null || true
    wait "$lock_pid" 2>/dev/null || true
    exit 1
fi
wait "$lock_pid"
[ ! -e /tmp/logpulse_test.lock ]
rm -f data/lock_test.log
echo "Bloqueo flock (segunda instancia rechazada rc=$dup_rc y archivo de bloqueo liberado) OK."

echo "=== [11/13] Panel ncurses interactivo via PTY real (teclas p, e, q) ==="
rm -f data/tui_test.log output/tui_test.csv /tmp/logpulse_tui.lock
python3 - <<'PY'
import fcntl, os, pty, select, struct, subprocess, termios, time

master_fd, slave_fd = pty.openpty()
fcntl.ioctl(slave_fd, termios.TIOCSWINSZ, struct.pack("HHHH", 24, 110, 0, 0))

env = os.environ.copy()
env["TERM"] = "xterm-256color"

def preexec():
    os.setsid()
    fcntl.ioctl(slave_fd, termios.TIOCSCTTY, 0)

proc = subprocess.Popen(
    [
        "./logpulse", "-m", "vivo", "-t", "2",
        "--csv", "output/tui_test.csv",
        "--lock-file", "/tmp/logpulse_tui.lock",
        "data/tui_test.log",
    ],
    stdin=slave_fd,
    stdout=slave_fd,
    stderr=slave_fd,
    preexec_fn=preexec,
    env=env,
    close_fds=True,
)
os.close(slave_fd)

chunks = []
def drain(duration):
    end = time.monotonic() + duration
    while time.monotonic() < end:
        r, _, _ = select.select([master_fd], [], [], 0.05)
        if master_fd in r:
            try:
                data = os.read(master_fd, 4096)
                if not data:
                    break
                chunks.append(data)
            except OSError:
                break

drain(0.35)
subprocess.run(
    ["./loggen", "-o", "data/tui_test.log", "-n", "200", "-r", "1000"],
    check=True,
    stdout=subprocess.DEVNULL,
)
drain(0.6)
os.write(master_fd, b"p")
drain(0.25)
os.write(master_fd, b"p")
drain(0.25)
os.write(master_fd, b"e")
drain(0.35)
os.write(master_fd, b"q")

rc = proc.wait(timeout=5)
drain(0.1)
os.close(master_fd)

rendered = b"".join(chunks).decode("utf-8", errors="ignore")
assert rc == 0, f"TUI exited with {rc}"
assert "LogPulse" in rendered, "Missing LogPulse header in ncurses PTY output"
assert "PAUSADO" in rendered, "Missing PAUSADO state after pressing p"
assert "CSV exportado" in rendered, "Missing CSV export confirmation after pressing e"
print("PTY ncurses render + p/e/q ok")
PY
grep -q "^summary,total_lines,200," output/tui_test.csv
[ -z "$(ls /dev/shm/logpulse_shm_* 2>/dev/null || true)" ]
[ ! -e /tmp/logpulse_tui.lock ]
rm -f data/tui_test.log output/tui_test.csv
echo "Panel ncurses PTY (teclas p, e, q, CSV 200 lineas y limpieza) OK."

echo "=== [12/13] Extension .gz: lectura comprimida via zcat (fork + exec + dup2) ==="
./loggen -o data/gz_test.log -n 15000 --seed 777 >/dev/null
gzip -c data/gz_test.log > data/gz_test.log.gz
./logpulse -m lote -t 4 --no-tui --no-lock --csv output/gz_plain.csv data/gz_test.log >/dev/null
./logpulse -m lote -t 4 --no-tui --no-lock --csv output/gz_test.csv data/gz_test.log.gz >/dev/null
grep -q "^summary,total_lines,15000," output/gz_test.csv
[ "$(grep '^summary,valid_requests,' output/gz_plain.csv)" = "$(grep '^summary,valid_requests,' output/gz_test.csv)" ]
[ "$(grep '^summary,total_bytes,' output/gz_plain.csv)" = "$(grep '^summary,total_bytes,' output/gz_test.csv)" ]
valgrind --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=all --error-exitcode=1 \
    ./logpulse_dbg -m lote -t 2 --no-tui --no-lock data/gz_test.log.gz >/dev/null
rm -f data/gz_test.log data/gz_test.log.gz output/gz_plain.csv output/gz_test.csv
echo "Extension .gz (15000 lineas exactas via zcat y Valgrind sin fugas) OK."

echo "=== [13/13] Extension --relanzar: recuperacion tras kill -9 desde ultimo offset ==="
rm -f data/relaunch_test.log output/relaunch_test.csv output/relaunch_test.out
./logpulse -m vivo -t 2 --no-tui --no-lock --relanzar --duracion 4 --csv output/relaunch_test.csv data/relaunch_test.log > output/relaunch_test.out 2>&1 &
relaunch_pid=$!
sleep 0.3
./loggen -o data/relaunch_test.log -n 300 -r 0 --seed 31 >/dev/null
sleep 0.5
w_pid=""
for _ in $(seq 1 30); do
    w_pid="$(pgrep -P "$relaunch_pid" | head -n 1 || true)"
    [ -n "$w_pid" ] && break
    sleep 0.05
done
if [ -z "$w_pid" ]; then
    echo "ERROR: No se encontro trabajador para prueba --relanzar."
    cat output/relaunch_test.out
    exit 1
fi
kill -9 "$w_pid"
sleep 0.5
./loggen -o data/relaunch_test.log -n 300 -r 0 --append --seed 32 >/dev/null
wait "$relaunch_pid"
grep -q "relanzado" output/relaunch_test.out
grep -q "^summary,total_lines,600," output/relaunch_test.csv
[ -z "$(ls /dev/shm/logpulse_shm_* 2>/dev/null || true)" ]
rm -f data/relaunch_test.log output/relaunch_test.csv output/relaunch_test.out
echo "Extension --relanzar (600/600 lineas continuas tras kill -9 y /dev/shm limpio) OK."

echo "=== VERIFICACION COMPLETA DEL PROYECTO: EXITOSA ==="
