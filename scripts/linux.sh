#!/usr/bin/env bash
# Build and test myredis on Linux (the epoll backend), in a Docker container.
#
#   scripts/linux.sh test  [test options]   # debug build, all tests
#   scripts/linux.sh asan  [test options]   # address + undefined behavior sanitizer
#   scripts/linux.sh tsan  [test options]   # thread sanitizer
#   scripts/linux.sh run   COMMAND...       # release build, then COMMAND
#   scripts/linux.sh perf  [options]        # profile the server under load (see perf.py)
#   scripts/linux.sh latency [options]      # p99, p99.9 at fixed loads (see latency.py)
#   scripts/linux.sh shell                  # a shell in the container
#
# Examples: scripts/linux.sh test --gtest_filter='Poller*'
#           scripts/linux.sh perf --single
#
# Needs a running Docker (with OrbStack: `orb start`). The source is mounted
# read-only and the builds live in the Docker volume myredis-linux-build, so
# nothing here touches the macOS build/ directory. In the container the source
# is /src and the release build /build/release.
set -euo pipefail
cd "$(dirname "$0")/.."

usage() { sed -n '2,/^set /{/^set /d;s/^# \{0,1\}//;p;}' "$0"; exit 2; }
[ $# -ge 1 ] || usage
mode=$1; shift

image=myredis-linux
docker build -q -t "$image" docker >/dev/null

tty=(); [ -t 0 ] && [ -t 1 ] && tty=(-it)
# seccomp=unconfined: tsan has to turn off address randomization (setarch -R),
# which Docker's default profile forbids. PERFMON and SYSLOG: perf, and the names
# of kernel functions in its reports.
in_container() {
  docker run --rm --init ${tty[@]+"${tty[@]}"} --security-opt seccomp=unconfined --cap-add SYS_PTRACE \
    --cap-add PERFMON --cap-add SYSLOG \
    -v "$PWD":/src:ro -v myredis-linux-build:/build -e PYTHONDONTWRITEBYTECODE=1 "$image" "$@"
}

build() {  # NAME TARGET CMAKE_OPTIONS...
  local name=$1 target=$2; shift 2
  in_container bash -c 'dir=$1 target=$2; shift 2
    { cmake -S /src -B "$dir" -G Ninja "$@" && cmake --build "$dir" --target "$target"; } > /tmp/log 2>&1 ||
      { cat /tmp/log; exit 1; }
    grep -A8 "warning:" /tmp/log || true' _ "/build/$name" "$target" "$@"
}

build_release() {  # [TARGET]
  build release "${1:-myredis}" -DCMAKE_BUILD_TYPE=RelWithDebInfo -DMYREDIS_BUILD_TESTS=OFF -DMYREDIS_BUILD_BENCH=OFF
}

case $mode in
  test)  build debug myredis_tests -DCMAKE_BUILD_TYPE=Debug -DMYREDIS_BUILD_BENCH=OFF
         in_container /build/debug/myredis_tests "$@" ;;
  asan)  build asan myredis_tests -DCMAKE_BUILD_TYPE=Debug -DSANITIZER=address -DMYREDIS_BUILD_BENCH=OFF
         # Without the fake stack (use-after-return checks): on Linux it is on by
         # default, and makes one test take over two minutes.
         in_container env ASAN_OPTIONS=detect_stack_use_after_return=0 /build/asan/myredis_tests "$@" ;;
  tsan)  build tsan myredis_tests -DCMAKE_BUILD_TYPE=Debug -DSANITIZER=thread -DMYREDIS_BUILD_BENCH=OFF
         in_container setarch -R /build/tsan/myredis_tests "$@" ;;
  run)   [ $# -ge 1 ] || usage
         build_release
         in_container "$@" ;;
  perf)  build_release
         in_container python3 /src/scripts/perf.py "$@" ;;
  latency)
         build_release; build_release myredis_bench_latency
         in_container python3 /src/scripts/latency.py "$@" ;;
  shell) in_container bash ;;
  *)     usage ;;
esac
