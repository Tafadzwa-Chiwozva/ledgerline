#!/usr/bin/env bash
# Replay the committed BTC-USD logs through the backtester and redraw the sweep.
# This does not open a socket. A new capture is scripts/m3_measure.sh with
# --record, and that capture is not part of CI.
set -euo pipefail
cd "$(dirname "$0")/.."
cmake --preset clang-release -DLEDGERLINE_BUILD_FUZZ=OFF
cmake --build --preset clang-release --target ledgerline-backtest
mkdir -p bench-results docs/charts
{
  echo "compiler $(clang++ --version | head -n 1)"
  echo "flags -O3 -DNDEBUG"
  echo "command ledgerline-backtest --replay fixtures/coinbase/btc-usd-180s.llf3 --product BTC-USD --latency-ns 10000000 --qty 0.0001 --levels 1 --maker-bps 50 --taker-bps 90 --csv bench-results/m4-latency-sweep.csv --logistic"
} > bench-results/m4-environment.txt
./build/clang-release/tools/ledgerline-backtest \
  --replay fixtures/coinbase/btc-usd-180s.llf3 \
  --product BTC-USD \
  --latency-ns 10000000 \
  --qty 0.0001 \
  --levels 1 \
  --maker-bps 50 \
  --taker-bps 90 \
  --csv bench-results/m4-latency-sweep.csv \
  --logistic \
  | tee bench-results/m4-run.txt
./build/clang-release/tools/ledgerline-backtest \
  --replay fixtures/coinbase/btc-usd-level2.llf3 \
  --product BTC-USD \
  --latency-ns 10000000 \
  --qty 0.0001 \
  --levels 1 \
  --maker-bps 50 \
  --taker-bps 90 \
  | tee bench-results/m4-short.txt
python3 scripts/m4_charts.py
