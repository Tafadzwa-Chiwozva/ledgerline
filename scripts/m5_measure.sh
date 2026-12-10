#!/usr/bin/env bash
# Localhost gateway round trip, then the held-out fee sweep on a level2 log.
# The fee sweep does not retune. LOG defaults to the long capture if present.
set -euo pipefail
cd "$(dirname "$0")/.."
cmake --preset clang-release -DLEDGERLINE_BUILD_FUZZ=OFF -DLEDGERLINE_BUILD_BENCH=OFF
cmake --build --preset clang-release --target ledgerline-gateway ledgerline-load ledgerline-backtest
mkdir -p bench-results
{
  echo "compiler $(clang++ --version | head -n 1)"
  echo "flags -O3 -DNDEBUG"
  echo "clock CLOCK_MONOTONIC"
} > bench-results/m5-environment.txt

PORT=50051
./build/clang-release/tools/ledgerline-gateway --listen "127.0.0.1:${PORT}" \
  --min-price 0 --ticks 100000 --max-orders 65536 --max-id 2000000 \
  > bench-results/m5-gateway-server.txt 2>&1 &
SERVER=$!
cleanup() { kill "$SERVER" 2>/dev/null || true; wait "$SERVER" 2>/dev/null || true; }
trap cleanup EXIT
for _ in 1 2 3 4 5 6 7 8 9 10; do
  if grep -q "listening" bench-results/m5-gateway-server.txt 2>/dev/null; then
    break
  fi
  sleep 0.2
done
./build/clang-release/tools/ledgerline-load --target "127.0.0.1:${PORT}" \
  --orders "${ORDERS:-100000}" --warmup "${WARMUP:-2000}" \
  | tee bench-results/m5-gateway.txt
cleanup
trap - EXIT

LOG="${LOG:-}"
if [[ -z "$LOG" && -f fixtures/coinbase/btc-usd-long.llf3 ]]; then
  LOG=fixtures/coinbase/btc-usd-long.llf3
elif [[ -z "$LOG" && -f /tmp/m5/btc-usd.llf3 ]]; then
  LOG=/tmp/m5/btc-usd.llf3
fi
if [[ -n "$LOG" ]]; then
  echo "fee_log ${LOG}" | tee -a bench-results/m5-environment.txt
  ./build/clang-release/tools/ledgerline-backtest \
    --replay "$LOG" \
    --product BTC-USD \
    --latency-ns 10000000 \
    --qty 0.0001 \
    --levels 1 \
    --maker-bps 50 \
    --taker-bps 90 \
    --fee-sweep bench-results/m5-fee-sweep.csv \
    | tee bench-results/m5-fee-run.txt
  python3 scripts/m5_charts.py
fi
