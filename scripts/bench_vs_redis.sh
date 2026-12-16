#!/usr/bin/env bash
# So sánh myredis (port 6380) với Redis thật (port 6379) bằng redis-benchmark.
#
# Chuẩn bị:  redis-server &            (Redis thật, port 6379)
#            ./build/release/myredis &  (myredis, port 6380)
# Chạy:      scripts/bench_vs_redis.sh [số request] [pipeline]
#
# Lưu ý: chỉ có ý nghĩa sau khi GET/SET đã được implement (giai đoạn 1).
set -euo pipefail

N=${1:-1000000}
P=${2:-16}

for port in 6379 6380; do
    if [ "$port" = 6379 ]; then name="redis"; else name="myredis"; fi
    echo "== $name (port $port), n=$N, pipeline=$P =="
    redis-benchmark -p "$port" -t set,get -n "$N" -P "$P" -r 100000 -q
    echo
done
