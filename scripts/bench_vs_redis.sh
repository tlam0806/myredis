#!/usr/bin/env bash
# Compare myredis (port 6380) with real Redis (port 6379) using redis-benchmark.
#
# Setup:  redis-server &            (real Redis, port 6379)
#         ./build/release/myredis &  (myredis, port 6380)
# Run:    scripts/bench_vs_redis.sh [requests] [pipeline]
#
# Note: only meaningful once GET/SET are implemented (phase 1).
set -euo pipefail

N=${1:-1000000}
P=${2:-16}

for port in 6379 6380; do
    if [ "$port" = 6379 ]; then name="redis"; else name="myredis"; fi
    echo "== $name (port $port), n=$N, pipeline=$P =="
    redis-benchmark -p "$port" -t set,get -n "$N" -P "$P" -r 100000 -q
    echo
done
