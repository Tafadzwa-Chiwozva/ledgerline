#!/usr/bin/env bash
# Record public BTC-USD level2. This opens a socket. CI does not run it.
# Duration defaults to 2700 seconds (45 minutes). The file is cut on a record
# boundary if it would pass --max-record-bytes.
set -euo pipefail
cd "$(dirname "$0")/.."
DURATION="${DURATION:-2700}"
OUT="${OUT:-fixtures/coinbase/btc-usd-long.llf3}"
cmake --preset clang-release -DLEDGERLINE_BUILD_FUZZ=OFF -DLEDGERLINE_BUILD_BENCH=OFF
cmake --build --preset clang-release --target ledgerline-feed
mkdir -p "$(dirname "$OUT")"
./build/clang-release/tools/ledgerline-feed \
  --product BTC-USD \
  --duration "$DURATION" \
  --record "$OUT" \
  --max-record-bytes "${MAX_RECORD_BYTES:-180000000}"
