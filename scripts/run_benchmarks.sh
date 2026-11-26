#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT_DIR"

make all >/dev/null
if [ ! -f data/access_1m.log ]; then
    make gen >/dev/null
fi

mkdir -p output

CORES="$(nproc)"
REPS=3

echo "============================================================"
echo " LogPulse Benchmarks (Nucleos disponibles: $CORES)"
echo " Archivo: data/access_1m.log ($(wc -l < data/access_1m.log) lineas)"
echo "============================================================"

echo "mode,run,elapsed_sec,lines_per_sec,minor_faults,major_faults,vmrss_before_kb,vmrss_after_kb,vmhwm_kb" > output/bench_io.csv

for mode in mmap read; do
    for r in $(seq 1 "$REPS"); do
        out="$(./logpulse -m lote -t 4 --no-tui --no-lock --io "$mode" data/access_1m.log)"
        row="$(python3 -c '
import re, sys
txt = sys.stdin.read()
def grab(pat):
    m = re.search(pat, txt)
    return m.group(1) if m else "0"
t = grab(r"Tiempo total\s*:\s*([0-9.]+)")
lps = grab(r"Rendimiento total\s*:\s*([0-9.]+)")
minf = grab(r"Fallos de pagina menores:\s*([0-9]+)")
majf = grab(r"Fallos de pagina mayores:\s*([0-9]+)")
rss = re.search(r"VmRSS \(antes -> despues\):\s*([0-9]+)\s*KB ->\s*([0-9]+)\s*KB", txt)
rb = rss.group(1) if rss else "0"
ra = rss.group(2) if rss else "0"
hwm = grab(r"VmHWM \(pico residente\)\s*:\s*([0-9]+)")
print(f"{sys.argv[1]},{sys.argv[2]},{t},{lps},{minf},{majf},{rb},{ra},{hwm}")
' "$mode" "$r" <<< "$out")"
        echo "$row" >> output/bench_io.csv
        echo "[bench_io] $row"
    done
done

echo "cores,threads,elapsed_sec,lines_per_sec,rps,vmrss_after_kb,vmhwm_kb" > output/bench_threads.csv

for th in 1 2 4 8; do
    out="$(./logpulse -m lote -t "$th" --no-tui --no-lock --io mmap data/access_1m.log)"
    row="$(python3 -c '
import re, sys
txt = sys.stdin.read()
def grab(pat):
    m = re.search(pat, txt)
    return m.group(1) if m else "0"
t = grab(r"Tiempo total\s*:\s*([0-9.]+)")
lps = grab(r"Rendimiento total\s*:\s*([0-9.]+)")
rps = grab(r"Peticiones/seg \(RPS\)\s*:\s*([0-9.]+)")
rss = re.search(r"VmRSS \(antes -> despues\):\s*[0-9]+\s*KB ->\s*([0-9]+)\s*KB", txt)
ra = rss.group(1) if rss else "0"
hwm = grab(r"VmHWM \(pico residente\)\s*:\s*([0-9]+)")
print(f"{sys.argv[1]},{sys.argv[2]},{t},{lps},{rps},{ra},{hwm}")
' "$CORES" "$th" <<< "$out")"
    echo "$row" >> output/bench_threads.csv
    echo "[bench_threads] $row"
done

echo "============================================================"
echo " Resultados guardados en:"
echo "   - output/bench_io.csv"
echo "   - output/bench_threads.csv"
echo "============================================================"
