#!/usr/bin/env bash
# Rebuild the release feed CLI and rerun the live BTC-USD capture.
# This talks to Coinbase. CI does not run it. Duration defaults to 900 seconds.
set -euo pipefail
cd "$(dirname "$0")/.."
DURATION="${DURATION:-900}"
cmake --preset clang-release -DLEDGERLINE_BUILD_FUZZ=OFF
cmake --build --preset clang-release --target ledgerline-feed
mkdir -p bench-results
./build/clang-release/tools/ledgerline-feed \
  --product BTC-USD \
  --duration "$DURATION" \
  --csv bench-results/m3-latency.csv \
  | tee bench-results/m3-console.txt
python3 scripts/m3_charts.py
