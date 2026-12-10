#!/usr/bin/env bash
# Replay a fixture through the book, then the short public level2 log through
# the backtester. --live also opens the Coinbase feed for 30 seconds.
set -euo pipefail
if [[ -x /usr/local/bin/ledgerline-replay && -d /opt/ledgerline/examples ]]; then
  BIN=/usr/local/bin
  ROOT=/opt/ledgerline
else
  ROOT="$(cd "$(dirname "$0")/.." && pwd)"
  BIN="${ROOT}/build/clang-release/tools"
fi
echo "== replay =="
"${BIN}/ledgerline-replay" --ticks 1000 --orders 100 --max-id 100 "${ROOT}/examples/demo.txt"
echo "== backtest =="
"${BIN}/ledgerline-backtest" \
  --replay "${ROOT}/fixtures/coinbase/btc-usd-level2.llf3" \
  --product BTC-USD \
  --latency-ns 10000000 \
  --qty 0.0001 \
  --levels 1
if [[ "${1:-}" == "--live" ]]; then
  echo "== live Coinbase BTC-USD, 30 seconds =="
  "${BIN}/ledgerline-feed" --product BTC-USD --duration 30
fi
