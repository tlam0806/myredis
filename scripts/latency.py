"""Latency of myredis and Redis at fixed loads. Run it with `scripts/linux.sh latency`.

Every request is timed from when it was due, not from when it was sent: see
bench/bench_latency.cpp. Rounds alternate between the servers; the tables show
the median round (and for p99.9, the lowest and highest round too).

The client's two threads never sleep, so they take the last two CPUs and the
server gets the others. Without that, a server thread that wakes up on one of them waits for the client's time
slice to end, about 3 ms: that was the p99 of every server, Redis included.

Options:
  --rounds N          default 3
  --seconds N         measured time per round and load (default 1)
  --loads RATE:BATCH  default: 50000:1 100000:1 200000:1 1000000:100 3000000:100
  --servers NAME      any of: threaded single redis (default: all)
"""
import argparse
import os
import subprocess
import sys

import bench

SERVERS = {
    "threaded": ["/build/release/myredis", "--port", "16391"],
    "single": ["/build/release/myredis", "--port", "16392", "--single"],
    "redis": ["redis-server", "--port", "16393", "--save", "", "--appendonly", "no"],
}
CLIENT = "/build/release/myredis_bench_latency"
FIELDS = ["rate", "p50", "p90", "p99", "p99.9", "p99.99", "max", "client"]


CPUS = os.cpu_count()
SERVER_CPUS = ["taskset", "-c", f"0-{CPUS - 3}"]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--rounds", type=int, default=3)
    parser.add_argument("--seconds", type=float, default=1)
    parser.add_argument("--loads", nargs="+",
                        default=["50000:1", "100000:1", "200000:1", "1000000:100", "3000000:100"])
    parser.add_argument("--servers", nargs="+", choices=SERVERS, default=list(SERVERS))
    args = parser.parse_args()

    runs = {}
    for r in range(args.rounds):
        for load in args.loads:
            rate, batch = load.split(":")
            for name in args.servers:
                # One server at a time: an idle Redis still wakes up 10 times a second.
                command = SERVERS[name]
                port = command[command.index("--port") + 1]
                proc = subprocess.Popen(SERVER_CPUS + command, stdout=subprocess.DEVNULL)
                try:
                    bench.wait_until_ready(name, proc, int(port))
                    out = subprocess.run([CLIENT, port, rate, batch, str(args.seconds)],
                                         check=True, stdout=subprocess.PIPE, text=True).stdout
                finally:
                    proc.terminate()
                    proc.wait()
                runs.setdefault((load, name), []).append(dict(zip(FIELDS, map(float, out.split()))))
        print(f"round {r + 1}/{args.rounds} done", file=sys.stderr)

    print("Latency in microseconds.\n")
    print("| Load/s | Batch | Server | Achieved/s | p50 | p90 | p99 | p99.9 (rounds) | p99.99 | max | client late p99.9 |")
    print("|---|---|---|---|---|---|---|---|---|---|---|")
    for (load, name), rounds in runs.items():
        middle = {f: sorted(x[f] for x in rounds)[len(rounds) // 2] for f in FIELDS}
        tail = sorted(x["p99.9"] for x in rounds)
        rate, batch = load.split(":")
        print(f"| {bench.human(int(rate))} | {batch} | {name} | {middle['rate']:,.0f} | {middle['p50']:.0f} | "
              f"{middle['p90']:.0f} | {middle['p99']:.0f} | {middle['p99.9']:.0f} ({tail[0]:.0f}–{tail[-1]:.0f}) | "
              f"{middle['p99.99']:.0f} | {middle['max']:.0f} | {middle['client']:.0f} |")


main()
