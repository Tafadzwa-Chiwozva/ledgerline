#!/usr/bin/env bash
# Regenerate M2 numbers, CSVs, and charts.
#
#   scripts/m2_measure.sh
#
# Optional:
#   HARNESS_DIR=/path/to/matching-engine-benchmark  also runs the flash1 harness
#   SEEDS=20                                        validate_seeds sample (needs HARNESS_DIR)
#   MESSAGES=400000                                 open-loop messages per rate
#
# The harness is not vendored. Clone
# https://github.com/flash1-dev/matching-engine-benchmark
# and point HARNESS_DIR at it. Audit mode needs liquibook_adapter.so, which
# scripts/build_baselines.sh liquibook builds.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="${BUILD_DIR:-$ROOT/build/m2-measure}"
OUT="$ROOT/bench-results"
MESSAGES="${MESSAGES:-400000}"
CORE="${CORE:-1}"
mkdir -p "$OUT" "$ROOT/docs/charts"

cmake -S "$ROOT" -B "$BUILD" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_CXX_COMPILER="${CXX:-clang++}" \
    -DCMAKE_CXX_FLAGS="-O3 -march=native" \
    -DLEDGERLINE_BUILD_FUZZ=OFF \
    -DLEDGERLINE_BUILD_TESTS=OFF
cmake --build "$BUILD" -j "$(nproc)" --target ledgerline-open-loop ledgerline_flash1

echo "open-loop latency"
"$BUILD/tools/ledgerline-open-loop" \
    --book both --window both \
    --messages "$MESSAGES" --warmup 500 --seed 23 --core "$CORE" \
    --rates 500000,1000000,2000000,4000000,6000000,8000000,12000000,16000000,24000000 \
    --csv "$OUT/open_loop.csv" \
    --cdf "$OUT/open_loop_cdf.csv"

# The service loop reports rdtsc cycles/op itself. perf stat and flamegraphs
# need a PMU. This guest's perf_event_open returns ENOENT for hardware events
# and there is no perf binary for kernel 6.18, so the script records that
# instead of inventing a flamegraph.
run_service() {
    local book="$1" window="$2" label="$3"
    "$BUILD/tools/ledgerline-open-loop" \
        --service --book "$book" --window "$window" \
        --messages 2500000 --seed 23 --core "$CORE" \
        --csv "$OUT/service_${label}.csv"
}

echo "service-time loops (rdtsc; no per-message clock)"
run_service fast tight fast_tight
run_service fast wide fast_wide
run_service map tight map_tight
run_service map wide map_wide
# perf stat / perf record only when the PMU actually accepts a hardware event.
# A missing perf binary, or a guest that returns ENOENT, is recorded as such.
# Do not draw a flamegraph from anything else.
if command -v perf >/dev/null 2>&1 && perf stat -e cycles -x, -- true >/dev/null 2>&1; then
    echo "perf stat available"
    perf stat -e cycles,instructions,cache-references,cache-misses,branches,branch-misses \
        -o "$OUT/perf_fast_tight.txt" -- \
        "$BUILD/tools/ledgerline-open-loop" --service --book fast --window tight \
        --messages 1500000 --seed 23 --core "$CORE" --csv "$OUT/service_perf_fast_tight.csv" \
        || true
    if perf record -F 997 -g --call-graph dwarf -o "$OUT/perf-fast.data" -- \
        "$BUILD/tools/ledgerline-open-loop" --service --book fast --window tight \
        --messages 1500000 --seed 23 --core "$CORE" --csv "$OUT/service_flame.csv"; then
        perf script -i "$OUT/perf-fast.data" > "$OUT/perf-fast.script"
        python3 "$ROOT/scripts/m2_flame.py" "$OUT/perf-fast.script" "$ROOT/docs/charts/flamegraph_fast.svg"
    fi
else
    {
        echo "perf stat and flamegraph: not collected."
        echo "perf_event_open for user-space hardware events returns ENOENT on this guest (no PMU)."
        echo "Kernel-inclusive events return EPERM at perf_event_paranoid=2."
        echo "/usr/bin/perf reports no tool build for kernel $(uname -r)."
        echo "cycles/op in the service CSVs is rdtsc around the whole loop."
    } | tee "$OUT/perf_unavailable.txt"
fi

if [[ -n "${HARNESS_DIR:-}" ]]; then
    echo "flash1 harness"
    cmake -S "$HARNESS_DIR" -B "$HARNESS_DIR/build" -DCMAKE_BUILD_TYPE=Release
    cmake --build "$HARNESS_DIR/build" -j "$(nproc)"
    if [[ ! -f "$HARNESS_DIR/liquibook_adapter.so" ]]; then
        (cd "$HARNESS_DIR" && bash scripts/build_baselines.sh liquibook)
    fi
    python3 - "$HARNESS_DIR" "$BUILD/libledgerline_flash1.so" "$OUT/harness_throughput.csv" << 'PY'
import csv, os, re, subprocess, sys
harness, so, dest = sys.argv[1:]
rows = []
windows = (("tight", None), ("wide", "2000000"))
for window, ticks in windows:
    env = os.environ.copy()
    if ticks is None:
        env.pop("LEDGERLINE_FLASH1_TICKS", None)
    else:
        env["LEDGERLINE_FLASH1_TICKS"] = ticks
    for scenario in ("static", "normal", "swing-25", "swing-40", "flash-crash"):
        for rep in range(1, 11):
            proc = subprocess.run(
                ["./harness", "--engine", so, "--scenario", scenario, "--mode", "perf",
                 "--seed", "23", "--count", "1000000"],
                cwd=harness, text=True, capture_output=True, check=False, env=env)
            text = proc.stdout + proc.stderr
            def grab(pat, text=text):
                m = re.search(pat, text)
                return m.group(1) if m else ""
            rows.append({
                "window": window,
                "scenario": scenario,
                "rep": rep,
                "messages": grab(r"Messages processed:\s+(\d+)"),
                "throughput_mmsgs": grab(r"Throughput:\s+([0-9.]+) M msgs/s"),
                "wall_s": grab(r"Wall time:\s+([0-9.]+) s"),
                "hash_status": grab(r"Status:\s+(\S+)"),
                "verdict": grab(r"Verdict:\s+(\S+)"),
                "prebuild_ns": grab(r"Pre-build cost:\s+([0-9.]+) ns/msg"),
            })
            print(window, scenario, rep, rows[-1]["throughput_mmsgs"], rows[-1]["hash_status"], flush=True)
with open(dest, "w", newline="") as f:
    w = csv.DictWriter(f, fieldnames=list(rows[0]))
    w.writeheader()
    w.writerows(rows)
PY
    (cd "$HARNESS_DIR" && ./harness --engine "$BUILD/libledgerline_flash1.so" \
        --scenario normal --mode audit --count 1000000 | tee "$OUT/harness_normal_audit.txt")
    if [[ -n "${SEEDS:-}" ]]; then
        (cd "$HARNESS_DIR" && python3 scripts/validate_seeds.py \
            --engine "$BUILD/libledgerline_flash1.so" --seeds "$SEEDS" \
            | tee "$OUT/validate_seeds.txt")
    fi
fi

python3 "$ROOT/scripts/m2_charts.py"
echo "done: $OUT"
