#!/usr/bin/env python3
"""Measure myredis and real Redis with redis-benchmark, over several alternating rounds.

Usage (from the project root):

    cmake --preset release && cmake --build --preset release
    scripts/bench.py                    # full: 5 rounds, about 10 minutes
    scripts/bench.py --quick            # 1 round, fewer requests: only for a quick try
    scripts/bench.py --servers myredis  # measure myredis only
    scripts/bench.py --servers myredis --baseline /path/to/old/myredis
                                        # before/after a change: two builds, alternating
    scripts/bench.py --value-size 500 --configs 1M:100 --no-growth
                                        # 500-byte values, one configuration, no growth run

The script starts the servers on their own ports (16380 and 16379, and 16381
for a --baseline build, so it doesn't touch servers already running), loads
keys, measures, then stops the servers. Then comes the growth run: each round
starts a fresh, empty server and SETs new keys into it, so the hash table grows
during the measurement. Results are printed as markdown tables to paste into
NOTES.md; progress goes to stderr.

How it measures:
  - Each round measures each server once, reversing the order between rounds,
    so background noise (other programs on the machine) affects all equally.
    The table shows the median, plus the min–max of throughput to show the noise.
  - To compare two builds of myredis, pass the old one with --baseline: it runs
    as a third server, "baseline", in the same rounds. Measuring one build after
    the other instead would count the machine's drift between the runs (heat,
    background load) as a difference between the builds. A last table then
    gives the change from baseline to myredis.
  - Before measuring, it loads almost every key, so GET always finds its key.
  - It reads the server process's CPU time before and after each measurement
    and divides by the number of requests: "code" is time running server code
    (user time), "kernel" is time in system calls such as read, write, kevent
    (system time).
  - When the pipeline is large but the server uses less than about 90% of a
    core, the client (redis-benchmark) is the bottleneck: that number doesn't
    measure the server.
  - "max" is the slowest request of the measurement. It catches rare pauses that
    p99 hides, such as a hash table growing all at once: one pause per doubling
    is far fewer than 1% of the requests. It is also noisy, since one hiccup of
    the machine is enough to set it, hence the min–max over the rounds.
"""

import argparse
import csv
import os
import platform
import shlex
import shutil
import socket
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

# Each configuration: (number of keys, pipeline, requests per measurement).
# Large enough for each measurement to last a few seconds.
CONFIGS = [
    (100_000, 1, 250_000),
    (100_000, 16, 3_000_000),
    (100_000, 100, 8_000_000),
    (1_000_000, 100, 8_000_000),
]
TESTS = ("set", "get")
# Growth run: SETs on random keys out of a huge key space, so almost every SET
# adds a new key (3M requests give about 2.96M distinct keys). myredis's table
# starts doubling at 0.75 load, the last time at about 1.57M keys; that doubling
# is spread over the next inserts and ends at about 2.8M keys.
GROWTH_REQUESTS = 3_000_000
GROWTH_KEYSPACE = 100_000_000
GROWTH_PIPELINE = 16
CLIENTS = 50  # connections; --clients changes it
BENCH_THREADS = 1  # threads redis-benchmark itself uses; --bench-threads changes it
VALUE_SIZE = 3  # bytes per value (redis-benchmark -d); --value-size changes it
PORTS = {"myredis": 16380, "redis": 16379, "baseline": 16381}


def die(message):
    sys.exit(f"bench.py: {message}")


def log(message):
    print(message, file=sys.stderr, flush=True)


def human(n):
    """2650000 -> '2.65M', 38400 -> '38.4K'."""
    for unit, size in (("M", 1e6), ("K", 1e3)):
        if n >= size:
            return f"{n / size:.3g}{unit}"
    return f"{n:.0f}"


# ---------------------------------------------------------------------------
# Servers
# ---------------------------------------------------------------------------

def port_in_use(port):
    with socket.socket() as s:
        return s.connect_ex(("127.0.0.1", port)) == 0


def wait_until_ready(name, proc, port, timeout=10.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            die(f"{name} exited right after starting (code {proc.returncode})")
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=1) as s:
                s.sendall(b"*1\r\n$4\r\nPING\r\n")
                if s.recv(16).startswith(b"+PONG"):
                    return
        except OSError:
            pass
        time.sleep(0.05)
    die(f"{name} did not answer PING within {timeout:.0f} seconds")


def parse_ps_time(text):
    """'3:04.56', '02:03:04.56' or '1-02:03:04.56' -> seconds."""
    days, _, rest = text.strip().rpartition("-")
    seconds = 0.0
    for part in rest.split(":"):
        seconds = seconds * 60 + float(part)
    return seconds + (int(days) * 86400 if days else 0)


def cpu_seconds(pid):
    """(user, system): CPU time the process has used since it started."""
    if sys.platform.startswith("linux"):
        with open(f"/proc/{pid}/stat") as f:
            fields = f.read().rpartition(")")[2].split()
        tick = os.sysconf("SC_CLK_TCK")
        return int(fields[11]) / tick, int(fields[12]) / tick
    # macOS: utime is user time, time is user + system.
    out = subprocess.check_output(["ps", "-o", "utime=,time=", "-p", str(pid)], text=True)
    user, total = (parse_ps_time(x) for x in out.split())
    return user, total - user


def rss_mb(pid):
    out = subprocess.check_output(["ps", "-o", "rss=", "-p", str(pid)], text=True)
    return int(out) / 1024


# ---------------------------------------------------------------------------
# Measuring
# ---------------------------------------------------------------------------

def redis_benchmark(port, test, requests, pipeline, keys, clients=None):
    """One redis-benchmark run. Returns (requests/s, p50 ms, p99 ms, max ms)."""
    cmd = ["redis-benchmark", "-p", str(port), "-t", test, "-n", str(requests),
           "-P", str(pipeline), "-r", str(keys), "-c", str(clients or CLIENTS),
           "-d", str(VALUE_SIZE), "--csv"]
    if BENCH_THREADS > 1:
        cmd += ["--threads", str(BENCH_THREADS)]
    out = subprocess.run(cmd, capture_output=True, text=True, timeout=600, check=True).stdout
    lines = out.splitlines()
    header = next((i for i, line in enumerate(lines) if line.startswith('"test"')), None)
    if header is not None:
        for row in csv.DictReader(lines[header:]):
            if row["test"] == test.upper():
                return (float(row["rps"]), float(row["p50_latency_ms"]),
                        float(row["p99_latency_ms"]), float(row["max_latency_ms"]))
    die(f"could not read redis-benchmark's output:\n{out}")


def fill(port, keys):
    # 15 SETs per key, on random keys: each key is missed with probability e^-15.
    redis_benchmark(port, "set", keys * 15, 200, keys, clients=50)


def measure(pid, port, test, requests, pipeline, keys):
    user0, sys0 = cpu_seconds(pid)
    rps, p50, p99, max_ms = redis_benchmark(port, test, requests, pipeline, keys)
    user1, sys1 = cpu_seconds(pid)
    seconds = requests / rps
    return {
        "rps": rps,
        "p50": p50,
        "p99": p99,
        "max": max_ms,
        "user_ns": (user1 - user0) / requests * 1e9,
        "kernel_ns": (sys1 - sys0) / requests * 1e9,
        "cpu_pct": ((user1 - user0) + (sys1 - sys0)) / seconds * 100,
    }


def start_server(name, command):
    proc = subprocess.Popen(command, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    wait_until_ready(name, proc, PORTS[name])
    return proc


def stop_servers(procs):
    for proc in procs.values():
        proc.terminate()
    for proc in procs.values():
        proc.wait()


def growth_runs(commands, names, rounds, scale):
    """Each round: a fresh empty server per name, SET new keys, measure, stop it."""
    results = {}  # server -> list of results, one per round
    requests = GROWTH_REQUESTS // scale
    for r in range(rounds):
        order = names if r % 2 == 0 else names[::-1]
        for name in order:
            procs = {name: start_server(name, commands[name])}
            try:
                m = measure(procs[name].pid, PORTS[name], "set", requests, GROWTH_PIPELINE,
                            GROWTH_KEYSPACE)
                m["rss"] = rss_mb(procs[name].pid)
            finally:
                stop_servers(procs)
            results.setdefault(name, []).append(m)
            log(f"[growth {r + 1}/{rounds}] {name}: {human(m['rps'])} requests/s, "
                f"max {m['max']:.1f} ms")
    return results


def run_all(procs, names, rounds, scale, configs):
    results = {}  # (keys, pipeline, command, server) -> list of results, one per round
    memory = {}   # keys -> {server: MB}
    total = len(configs) * rounds * len(TESTS) * len(names)
    done = 0
    filled = None
    for keys, pipeline, requests in configs:
        requests //= scale
        if keys != filled:
            log(f"Loading {human(keys)} keys...")
            for name in names:
                fill(PORTS[name], keys)
            memory[keys] = {name: rss_mb(procs[name].pid) for name in names}
            filled = keys
        for r in range(rounds):
            order = names if r % 2 == 0 else names[::-1]
            for test in TESTS:
                for name in order:
                    m = measure(procs[name].pid, PORTS[name], test, requests, pipeline, keys)
                    results.setdefault((keys, pipeline, test, name), []).append(m)
                    done += 1
                    log(f"[{done}/{total}] {human(keys)} keys, pipeline {pipeline}, "
                        f"{test.upper()}, {name}: {human(m['rps'])} requests/s")
    return results, memory


# ---------------------------------------------------------------------------
# Report
# ---------------------------------------------------------------------------

def machine():
    if sys.platform == "darwin":
        cpu = subprocess.run(["sysctl", "-n", "machdep.cpu.brand_string"],
                             capture_output=True, text=True).stdout.strip()
        os_name = "macOS " + platform.mac_ver()[0]
    else:
        cpu = platform.machine()
        with open("/proc/cpuinfo") as f:
            for line in f:
                if line.startswith("model name"):
                    cpu = line.split(":", 1)[1].strip()
                    break
        os_name = f"{platform.system()} {platform.release()}"
    return f"{cpu}, {os.cpu_count()} cores, {os_name}"


def report(results, memory, names, rounds):
    print(f"Machine: {machine()}")
    if "redis" in names:
        version = subprocess.run(["redis-server", "--version"], capture_output=True, text=True).stdout
        print(f"Redis: {version.split('v=')[1].split()[0]}, persistence off")
    print(f"{CLIENTS} clients, redis-benchmark threads: {BENCH_THREADS}, "
          f"{VALUE_SIZE}-byte values. Each cell is the median of {rounds} rounds.\n")

    print("| Keys | Pipeline | Command | Server | requests/s | min–max | p50 (ms) | p99 (ms) "
          "| max (ms) | CPU code (ns/req) | CPU kernel (ns/req) | server CPU |")
    print("|---|---|---|---|---|---|---|---|---|---|---|---|")
    client_bound = []
    for (keys, pipeline, test, name), runs in results.items():
        def med(field):
            return statistics.median(run[field] for run in runs)
        rps = [run["rps"] for run in runs]
        print(f"| {human(keys)} | {pipeline} | {test.upper()} | {name} | {human(med('rps'))} "
              f"| {human(min(rps))}–{human(max(rps))} | {med('p50'):.2f} | {med('p99'):.2f} "
              f"| {med('max'):.2f} | {med('user_ns'):.0f} | {med('kernel_ns'):.0f} "
              f"| {med('cpu_pct'):.0f}% |")
        if pipeline > 1 and med("cpu_pct") < 90:
            client_bound.append(f"{name}, {human(keys)} keys, pipeline {pipeline}, {test.upper()}")

    print("\nMemory (RSS, MB) after loading the keys:\n")
    print("| Keys | " + " | ".join(names) + " |")
    print("|---" * (len(names) + 1) + "|")
    for keys, by_server in memory.items():
        print(f"| {human(keys)} | " + " | ".join(f"{by_server[n]:.1f}" for n in names) + " |")

    if client_bound:
        print("\nThe server used less than 90% of a core, so the client may be the bottleneck:")
        for line in client_bound:
            print(f"- {line}")


def report_growth(growth, names, rounds, scale):
    requests = GROWTH_REQUESTS // scale
    print(f"\nGrowth run: a fresh empty server, {human(requests)} SETs on random keys out of "
          f"{human(GROWTH_KEYSPACE)} (almost all new), pipeline {GROWTH_PIPELINE}. "
          f"Median of {rounds} rounds:\n")
    print("| Server | requests/s | p99 (ms) | max (ms) | max min–max | RSS at the end (MB) |")
    print("|---|---|---|---|---|---|")
    for name in names:
        runs = growth[name]
        def med(field):
            return statistics.median(run[field] for run in runs)
        maxes = [run["max"] for run in runs]
        print(f"| {name} | {human(med('rps'))} | {med('p99'):.2f} | {med('max'):.1f} "
              f"| {min(maxes):.1f}–{max(maxes):.1f} | {med('rss'):.1f} |")


def report_change(results, growth, rounds):
    """Change from the baseline build to myredis, measured in the same rounds."""
    def med(runs, field):
        return statistics.median(run[field] for run in runs)

    def pct(before, after):
        return f"{(after - before) / before * 100:+.1f}%"

    print("\nChange from baseline to myredis (medians; the ranges show whether the\n"
          "min–max of the two builds overlap):\n")
    print("| Keys | Pipeline | Command | requests/s baseline → myredis | change | ranges overlap "
          "| p99 (ms) | CPU code (ns/req) |")
    print("|---|---|---|---|---|---|---|---|")
    for (keys, pipeline, test, name), new in results.items():
        if name != "myredis" or (keys, pipeline, test, "baseline") not in results:
            continue
        old = results[(keys, pipeline, test, "baseline")]
        old_rps = [run["rps"] for run in old]
        new_rps = [run["rps"] for run in new]
        overlap = max(old_rps) >= min(new_rps) and max(new_rps) >= min(old_rps)
        overlap_text = "1 round" if rounds < 2 else ("yes" if overlap else "no")
        print(f"| {human(keys)} | {pipeline} | {test.upper()} "
              f"| {human(med(old, 'rps'))} → {human(med(new, 'rps'))} "
              f"| {pct(med(old, 'rps'), med(new, 'rps'))} | {overlap_text} "
              f"| {med(old, 'p99'):.2f} → {med(new, 'p99'):.2f} "
              f"| {med(old, 'user_ns'):.0f} → {med(new, 'user_ns'):.0f} |")
    if not growth:
        return
    old, new = growth["baseline"], growth["myredis"]
    print(f"| growth run | {GROWTH_PIPELINE} | SET "
          f"| {human(med(old, 'rps'))} → {human(med(new, 'rps'))} "
          f"| {pct(med(old, 'rps'), med(new, 'rps'))} | | max {med(old, 'max'):.1f} → "
          f"{med(new, 'max'):.1f} | |")


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--servers", default="myredis,redis",
                        help="servers to measure, comma-separated (default: myredis,redis)")
    parser.add_argument("--rounds", type=int, default=5,
                        help="rounds per configuration (default: 5)")
    parser.add_argument("--quick", action="store_true",
                        help="1 round, 5 times fewer requests: only for a quick try")
    parser.add_argument("--myredis", type=Path, default=ROOT / "build" / "release" / "myredis",
                        help="myredis executable to measure (default: build/release/myredis)")
    parser.add_argument("--baseline", type=Path,
                        help="another myredis executable, e.g. a build of an older commit, "
                             "measured in the same rounds to compare with --myredis")
    parser.add_argument("--myredis-args", default="",
                        help='options for myredis, e.g. --myredis-args="--shards 4"')
    parser.add_argument("--baseline-args", default="",
                        help='options for the baseline, e.g. --baseline-args=--single')
    parser.add_argument("--value-size", type=int, default=3,
                        help="bytes per value (default: 3, redis-benchmark's default)")
    parser.add_argument("--clients", type=int, default=50, help="connections (default: 50)")
    parser.add_argument("--bench-threads", type=int, default=1,
                        help="threads redis-benchmark uses (default: 1); raise it when the "
                             "client is the bottleneck, as it can be for a threaded server")
    parser.add_argument("--requests", type=int,
                        help="requests per measurement, instead of each configuration's own")
    parser.add_argument("--configs",
                        help="only these configurations, as KEYS:PIPELINE, comma-separated "
                             "(e.g. 1M:100,100K:100; default: all)")
    parser.add_argument("--no-growth", action="store_true", help="skip the growth run")
    args = parser.parse_args()

    global VALUE_SIZE, CLIENTS, BENCH_THREADS
    if min(args.clients, args.bench_threads) < 1 or (args.requests is not None and args.requests < 1):
        die("--clients, --bench-threads and --requests must be at least 1")
    CLIENTS, BENCH_THREADS = args.clients, args.bench_threads
    if args.value_size < 1:
        die("--value-size must be at least 1")
    VALUE_SIZE = args.value_size
    configs = CONFIGS
    if args.configs:
        wanted = {c.strip() for c in args.configs.split(",") if c.strip()}
        configs = [c for c in CONFIGS if f"{human(c[0])}:{c[1]}" in wanted]
        known = {f"{human(k)}:{pl}" for k, pl, _ in CONFIGS}
        if unknown := wanted - known:
            die(f"unknown --configs {', '.join(sorted(unknown))}; known: {', '.join(sorted(known))}")

    if args.requests:
        configs = [(k, pl, args.requests) for k, pl, _ in configs]

    names = [n.strip() for n in args.servers.split(",") if n.strip()]
    if not names or any(n not in ("myredis", "redis") for n in names):
        die("--servers only accepts myredis and/or redis")
    if args.baseline:
        if "myredis" not in names:
            die("--baseline compares with myredis: keep myredis in --servers")
        if not args.baseline.exists():
            die(f"{args.baseline} not found")
        names.insert(0, "baseline")
    rounds = 1 if args.quick else args.rounds
    scale = 5 if args.quick else 1

    for tool in ["redis-benchmark"] + (["redis-server"] if "redis" in names else []):
        if not shutil.which(tool):
            die(f"{tool} not found: install it with brew install redis")
    if "myredis" in names and not args.myredis.exists():
        die(f"{args.myredis} not found: run cmake --preset release && cmake --build --preset release")
    for name in names:
        if port_in_use(PORTS[name]):
            die(f"port {PORTS[name]} is already used by another program")

    with tempfile.TemporaryDirectory() as tmp:
        commands = {
            "myredis": [str(args.myredis), "--port", str(PORTS["myredis"]),
                        *shlex.split(args.myredis_args)],
            "baseline": [str(args.baseline), "--port", str(PORTS["baseline"]),
                         *shlex.split(args.baseline_args)],
            "redis": ["redis-server", "--port", str(PORTS["redis"]), "--bind", "127.0.0.1",
                      "--save", "", "--appendonly", "no", "--dir", tmp],
        }
        procs = {}
        try:
            for name in names:
                procs[name] = start_server(name, commands[name])
            results, memory = run_all(procs, names, rounds, scale, configs)
            stop_servers(procs)
            procs = {}
            growth = None if args.no_growth else growth_runs(commands, names, rounds, scale)
        except KeyboardInterrupt:
            die("stopped before the end")
        finally:
            stop_servers(procs)

    report(results, memory, names, rounds)
    if growth:
        report_growth(growth, names, rounds, scale)
    if "baseline" in names:
        report_change(results, growth, rounds)


if __name__ == "__main__":
    main()
