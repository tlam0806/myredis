# Linux environment for the epoll backend: compiler, tests, redis-benchmark.
# Use it through scripts/linux.sh.
FROM ubuntu:24.04
RUN apt-get update \
 && apt-get install -y --no-install-recommends \
      ca-certificates cmake g++ gdb libc6-dbg linux-tools-generic ninja-build procps python3 redis-server redis-tools strace \
 && rm -rf /var/lib/apt/lists/* \
 && ln -sf /usr/lib/linux-tools/*/perf /usr/local/bin/perf
# (The link: Ubuntu's own /usr/bin/perf refuses a kernel that isn't Ubuntu's.)
WORKDIR /src
