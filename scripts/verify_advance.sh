#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT_DIR"

echo "=== [1/8] Compilacion limpia sin advertencias ==="
make clean
build_out="$(make 2>&1)"
echo "$build_out"
if echo "$build_out" | grep -qi "warning:"; then
    echo "ERROR: Se detectaron advertencias de compilacion."
    exit 1
fi

echo "=== [2/8] Generacion de 1 000 000 de lineas (make gen) ==="
make gen
line_count="$(wc -l < data/access_1m.log)"
echo "Lineas en data/access_1m.log: $line_count"
if [ "$line_count" -ne 1000000 ]; then
    echo "ERROR: Se esperaban 1000000 lineas, se obtuvieron $line_count"
    exit 1
fi

echo "=== [3/8] Modo lote 1M lineas + comparativa mmap vs read + CSV ==="
mkdir -p output
cmp_out="$(./logpulse -m lote -t 4 --io compare --csv output/metrics_1m.csv data/access_1m.log)"
echo "$cmp_out"
echo "$cmp_out" | grep -q "Coincidencia exacta de metricas: SI"
[ -s output/metrics_1m.csv ]
grep -q "^summary,total_lines,1000000," output/metrics_1m.csv
grep -q "^top_ip," output/metrics_1m.csv
grep -q "^top_url," output/metrics_1m.csv
grep -q "^top_slow_url," output/metrics_1m.csv

echo "=== [4/8] Prueba de rotacion (loggen --rotar) y casos borde ==="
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
./logpulse -m lote -t 2 --io mmap data/empty_test.log >/dev/null
./logpulse -m lote -t 2 --io read data/empty_test.log >/dev/null
rm -f data/empty_test.log

set +e
./logpulse -m vivo >/dev/null
vivo_rc=$?
set -e
if [ "$vivo_rc" -ne 2 ]; then
    echo "ERROR: -m vivo debia retornar codigo 2, retorno $vivo_rc"
    exit 1
fi
echo "Rotacion (inodos $inode_old -> $inode_cur), archivo vacio y -m vivo verificados OK."

echo "=== [5/8] ThreadSanitizer (-fsanitize=thread) ==="
make tsan
./loggen -o data/tsan_test.log -n 30000 >/dev/null
set +e
tsan_out="$(./logpulse_tsan -m lote -t 4 --io compare data/tsan_test.log 2>&1)"
tsan_rc=$?
set -e
if [ "$tsan_rc" -ne 0 ] && echo "$tsan_out" | grep -q "unexpected memory mapping"; then
    echo "[tsan] ASLR conflictivo detectado; ejecutando con setarch $(uname -m) -R..."
    setarch "$(uname -m)" -R ./logpulse_tsan -m lote -t 4 --io compare data/tsan_test.log >/dev/null
else
    echo "$tsan_out" >/dev/null
    if [ "$tsan_rc" -ne 0 ]; then
        echo "$tsan_out"
        exit "$tsan_rc"
    fi
fi
rm -f data/tsan_test.log
echo "ThreadSanitizer: 0 condiciones de carrera."

echo "=== [6/8] Valgrind (--leak-check=full, sin fugas ni errores) ==="
make valgrind
valgrind --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=all --error-exitcode=1 \
    ./loggen_dbg -o data/vg_test.log -n 10000 >/dev/null
valgrind --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=all --error-exitcode=1 \
    ./logpulse_dbg -m lote -t 4 --io mmap --csv output/vg_test.csv data/vg_test.log >/dev/null
valgrind --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=all --error-exitcode=1 \
    ./logpulse_dbg -m lote -t 4 --io read data/vg_test.log >/dev/null
rm -f data/vg_test.log output/vg_test.csv
echo "Valgrind: 0 fugas y 0 errores en loggen, mmap+CSV y read."

echo "=== [7/8] Verificacion de diagrama PDF de 1 pagina ==="
[ -f arquitectura_avance.pdf ]
pdf_pages="$(pdfinfo arquitectura_avance.pdf | awk '/^Pages:/ {print $2}')"
echo "Paginas en arquitectura_avance.pdf: $pdf_pages"
if [ "$pdf_pages" -ne 1 ]; then
    echo "ERROR: arquitectura_avance.pdf debe tener exactamente 1 pagina."
    exit 1
fi

echo "=== [8/8] Coordinador multiproceso (fork, waitpid, SHM, sem, pipe) ==="
./loggen -o data/mp_1.log -n 10000 --seed 101 >/dev/null
./loggen -o data/mp_2.log -n 10000 --seed 202 >/dev/null
./logpulse -m lote -t 2 --multiproceso --csv output/mp_test.csv data/mp_1.log data/mp_2.log >/dev/null
grep -q "^summary,total_lines,20000," output/mp_test.csv
shm_leftover="$(ls /dev/shm/logpulse_shm_* 2>/dev/null || true)"
if [ -n "$shm_leftover" ]; then
    echo "ERROR: Quedaron segmentos residuales en /dev/shm: $shm_leftover"
    exit 1
fi
valgrind --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=all --error-exitcode=1 \
    ./logpulse_dbg -m lote -t 2 --multiproceso data/mp_1.log data/mp_2.log >/dev/null
shm_leftover_vg="$(ls /dev/shm/logpulse_shm_* 2>/dev/null || true)"
if [ -n "$shm_leftover_vg" ]; then
    echo "ERROR: Quedaron segmentos residuales tras valgrind: $shm_leftover_vg"
    exit 1
fi
rm -f data/mp_1.log data/mp_2.log output/mp_test.csv
echo "Multiproceso IPC (20000 lineas), /dev/shm limpio y Valgrind padre sin fugas OK."

echo "=== VERIFICACION COMPLETA DEL AVANCE: EXITOSA ==="
