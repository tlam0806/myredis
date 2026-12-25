# Linux environment for the epoll backend: compiler, tests, redis-benchmark.
# Use it through scripts/linux.sh.
FROM ubuntu:24.04
RUN apt-get update \
 && apt-get install -y --no-install-recommends \
      ca-certificates cmake g++ gdb ninja-build procps python3 redis-server redis-tools strace \
 && rm -rf /var/lib/apt/lists/*
WORKDIR /src
