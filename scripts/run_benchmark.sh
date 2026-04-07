#!/usr/bin/env bash
# benchmark.sh — Start server, run benchmark, print leaderboard-ready results
set -euo pipefail

HOST=127.0.0.1
PORT=9001          # separate port so we don't conflict with a running server
ROWS=${1:-10000000}

BIN=./bin

echo "═══════════════════════════════════════════════════════"
echo "  FlexQL Performance Benchmark  (${ROWS} rows)"
echo "═══════════════════════════════════════════════════════"

# Clean previous data
rm -rf data/tables data/indexes data/wal data/catalog.bin
mkdir -p data/tables data/indexes data/wal

# Build if needed
make -s all

# Start server in background
$BIN/flexql-server $PORT &
SERVER_PID=$!
trap "kill $SERVER_PID 2>/dev/null; exit" INT TERM EXIT

# Wait for server to be ready
sleep 0.5
for i in $(seq 1 20); do
    nc -z $HOST $PORT 2>/dev/null && break
    sleep 0.1
done

# Run benchmark
$BIN/flexql-bench $HOST $PORT --rows $ROWS

# Capture peak memory from server process
if [[ -f /proc/$SERVER_PID/status ]]; then
    VM_PEAK=$(grep VmPeak /proc/$SERVER_PID/status | awk '{print $2}')
    VM_RSS=$(grep VmRSS  /proc/$SERVER_PID/status | awk '{print $2}')
    echo ""
    echo "Server memory (at end of benchmark):"
    echo "  VmPeak : ${VM_PEAK} kB  ($(( VM_PEAK / 1024 )) MB)"
    echo "  VmRSS  : ${VM_RSS}  kB  ($(( VM_RSS  / 1024 )) MB)"
fi

kill $SERVER_PID 2>/dev/null || true
