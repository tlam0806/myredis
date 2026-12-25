#!/usr/bin/env python3
"""Profile myredis under load and show what each thread spends its time on (macOS only).

Usage (from the project root):

    scripts/profile.py                          # GET, 50 clients, pipeline 100
    scripts/profile.py --test set --pipeline 1
    scripts/profile.py --server-args=--single   # the single-threaded server
    scripts/profile.py --server-args="--shards 3 --client-threads 1"

It builds the release version, starts it on its own port (16390), loads 100K
keys, sends requests with redis-benchmark, and runs `sample` meanwhile: about
once per millisecond, sample notes which function each thread is in. Then it
stops everything it started.

The summary counts the function a thread was really in, not its callers. To see
who called it, search for its name in the full profile (build/profile.txt) and
read the lines above.

"waiting" is time asleep with nothing to do: a shard waiting for a notify, or a
thread waiting in Poller::wait(). The rest is work, or waiting for a lock.
"""

import argparse
import collections
import re
import shlex
import shutil
import socket
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PORT = 16390
KEYS = 100_000


def die(message):
    sys.exit(f"profile.py: {message}")


def port_open():
    with socket.socket() as s:
        return s.connect_ex(("127.0.0.1", PORT)) == 0


def benchmark_command(test, requests, pipeline, clients):
    return ["redis-benchmark", "-p", str(PORT), "-t", test, "-n", str(requests), "-P", str(pipeline),
            "-r", str(KEYS), "-c", str(clients), "-q"]


def stop(proc):
    if proc.poll() is None:
        proc.terminate()
    proc.wait()


def record(args, output):
    """Run the server and the load, and write sample's report to `output`."""
    quiet = {"stdout": subprocess.DEVNULL, "stderr": subprocess.DEVNULL}
    server = subprocess.Popen([str(ROOT / "build/release/myredis"), "--port", str(PORT),
                               *shlex.split(args.server_args)], **quiet)
    load = None
    try:
        deadline = time.monotonic() + 5
        while not port_open():
            if server.poll() is not None or time.monotonic() > deadline:
                die("the server did not start: check --server-args")
            time.sleep(0.05)
        subprocess.run(benchmark_command("set", KEYS * 15, 100, 50), check=True, **quiet)
        # Far more requests than needed: the load is stopped after the profile.
        load = subprocess.Popen(
            benchmark_command(args.test, 2_000_000_000, args.pipeline, args.clients), **quiet)
        time.sleep(1)
        subprocess.run(["sample", str(server.pid), str(args.seconds), "-mayDie", "-file", str(output)],
                       check=True, **quiet)
        if load.poll() is not None:
            die("the load stopped before the profile was done")
    finally:
        if load:
            stop(load)
        stop(server)


def summarize(report, top):
    """Print, for each thread, how long it waited and the functions it was in most."""
    graph = report.split("Call graph:")[1].split("Total number in stack")[0]
    for block in re.split(r"\n(?=    \d+ Thread_)", graph):
        nodes = []  # (depth, samples, function), in the order of the report
        for line in block.splitlines():
            if m := re.match(r"^([ +!:|]*)(\d+) (.*)$", line):
                name = re.split(r"  \(in | \+ \d", m[3])[0]
                nodes.append((len(m[1]), int(m[2]), name))
        if not nodes:
            continue
        total = nodes[0][1]
        own = collections.Counter()  # samples in the function itself, not in what it called
        waiting = 0
        path = []
        for i, (depth, samples, name) in enumerate(nodes):
            while path and path[-1][0] >= depth:
                path.pop()
            in_children = 0
            child_depth = None
            for d, n, _ in nodes[i + 1:]:
                if d <= depth:
                    break
                child_depth = d if child_depth is None else child_depth
                if d == child_depth:
                    in_children += n
            mine = samples - in_children
            polling = any("Poller::wait" in p[1] for p in path)
            if name == "__psynch_cvwait" or (name == "kevent" and polling):
                waiting += mine
            elif mine > 0:
                own["kevent (Poller::wake)" if name == "kevent" else name] += mine
            path.append((depth, name))

        if "Shard::run" in block:
            role = "shard"
        elif "ClientThread::run" in block:
            role = "client thread"
        elif "Acceptor::run" in block:
            role = "acceptor"
        else:
            role = "main thread"
        print(f"\n{role}: waiting {waiting / total:.0%}, working {1 - waiting / total:.0%}")
        for name, samples in own.most_common(top):
            if samples / total >= 0.005:
                print(f"  {samples / total:6.1%}  {name[:90]}")


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--test", default="get", choices=("get", "set"))
    parser.add_argument("--pipeline", type=int, default=100)
    parser.add_argument("--clients", type=int, default=50)
    parser.add_argument("--seconds", type=int, default=5, help="how long to profile (default: 5)")
    parser.add_argument("--server-args", default="", help='e.g. --server-args="--shards 3"')
    parser.add_argument("--top", type=int, default=12, help="functions per thread (default: 12)")
    args = parser.parse_args()

    if sys.platform != "darwin":
        die("needs macOS's sample; on Linux use perf")
    if not shutil.which("redis-benchmark"):
        die("redis-benchmark not found: install it with brew install redis")
    if port_open():
        die(f"port {PORT} is already used: stop the server you started there first")
    subprocess.run(["cmake", "--build", "build/release", "--target", "myredis"], cwd=ROOT, check=True,
                   stdout=subprocess.DEVNULL)

    output = ROOT / "build" / "profile.txt"
    print(f"Profiling {args.test.upper()}, {args.clients} clients, pipeline {args.pipeline}, "
          f"for {args.seconds} seconds...", flush=True)
    record(args, output)
    summarize(output.read_text(), args.top)
    print(f"\nFull profile: {output.relative_to(ROOT)}")


if __name__ == "__main__":
    main()
