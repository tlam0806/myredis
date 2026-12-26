"""Profile myredis under GET load with Linux perf. Run it with `scripts/linux.sh perf`.

Prints, per kind of thread, a tree of which function calls which, with the share
of that kind's CPU time. Options after `perf`:

  --pipeline N      commands per batch (default 100)
  --seconds N       how long to record (default 5)
  --min N           hide functions below N percent (default 3)
  --viewer          then open perf's own viewer
  anything else     goes to the server, e.g. --single, or --shards 1

perf only sees threads while they run on a CPU, not while they sleep or wait.
"""
import argparse
import re
import subprocess
import sys
import time

PORT = "16390"
DATA = "/tmp/perf.data"
FREQUENCY = 999
# The function that a thread spends its life in tells what kind of thread it is.
KINDS = {"Shard::run()": "shard", "ClientThread::run()": "client thread",
         "Acceptor::run()": "acceptor", "Server::run()": "server (--single)"}


def short(name):
    """myredis::HashTable<...>::find<...>(...) const -> HashTable::find"""
    name = name.replace("(anonymous namespace)::", "").replace("myredis::", "")
    name = re.sub(r"operator(<<|<=>|<=|<|>>|>=|>|\(\))", "operator", name)
    kept, depth = "", 0
    for c in name:
        if c in "<(":
            if c == "(" and depth == 0:
                break
            depth += 1
        elif c in ">)":
            depth -= 1
        elif depth == 0:
            kept += c
    kept = kept.strip().split(" ")[-1]  # drop the return type
    atomic = re.fullmatch(r"__aarch64_(cas|swp|ldadd|ldclr|ldset|ldeor)\d+_\w+", kept)
    if atomic:
        kind = {"cas": "compare-and-swap", "swp": "exchange"}.get(atomic[1], "read-modify-write")
        return f"atomic {kind} ({kept.removeprefix('__aarch64_')})"
    return "free" if kept.startswith("cfree") else kept.split("@")[0]


def read_stacks():
    """One (thread id, [outermost function, ..., innermost function]) per sample."""
    out = subprocess.run(["perf", "script", "-i", DATA, "--no-inline", "-F", "tid,ip,sym,dso"],
                         check=True, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True).stdout
    for sample in out.split("\n\n"):
        lines = sample.strip().splitlines()
        if lines:
            stack = []
            for line in reversed(lines[1:]):  # "address function (file)"
                function, _, file = line.strip().partition(" ")[2].rpartition(" (")
                if file.startswith("[kernel"):
                    stack.append("[kernel]")
                    break  # which kernel functions: see --viewer
                stack.append(function)
            yield lines[0].strip(), stack


class Node:
    def __init__(self):
        self.total = 0  # samples in this function or in anything it called
        self.own = 0    # samples in this function itself
        self.calls = {}


def print_tree(node, all_samples, least, prefix=""):
    children = sorted(node.calls.items(), key=lambda item: -item[1].total)
    children = [(name, child) for name, child in children if 100 * child.total / all_samples >= least]
    for i, (name, child) in enumerate(children):
        last = i == len(children) - 1
        print(f"{100 * child.total / all_samples:6.0f}% {100 * child.own / all_samples:6.0f}%   "
              f"{prefix}{'└ ' if last else '├ '}{name}")
        print_tree(child, all_samples, least, prefix + ("  " if last else "│ "))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--pipeline", type=int, default=100)
    parser.add_argument("--seconds", type=int, default=5)
    parser.add_argument("--min", type=float, default=3)
    parser.add_argument("--viewer", action="store_true")
    args, server_args = parser.parse_known_args()

    quiet = {"stdout": subprocess.DEVNULL, "stderr": subprocess.DEVNULL}
    bench = ["redis-benchmark", "-p", PORT, "-r", "100000", "-q"]
    load = None
    server = subprocess.Popen(["/build/release/myredis", "--port", PORT, *server_args],
                              stdout=subprocess.DEVNULL)
    try:
        time.sleep(0.5)
        if server.poll() is not None:
            sys.exit("the server didn't start")
        print("filling 100K keys, then recording...", flush=True)
        subprocess.run([*bench, "-t", "set", "-n", "1000000", "-P", "50"], check=True, **quiet)
        load = subprocess.Popen([*bench, "-t", "get", "-n", "2000000000", "-P", str(args.pipeline),
                                 "--threads", "2"], **quiet)
        time.sleep(1.5)
        # cpu-clock: a virtual machine may have no hardware counters.
        subprocess.run(["perf", "record", "-o", DATA, "-e", "cpu-clock", "-F", str(FREQUENCY), "-g",
                        "-p", str(server.pid), "--", "sleep", str(args.seconds)], check=True, **quiet)
        if load.poll() is not None:
            sys.exit("redis-benchmark stopped early: nothing to measure")
    finally:
        if load is not None:
            load.kill()
            load.wait()
        server.terminate()
        server.wait()

    trees, threads, samples = {}, {}, 0
    for thread, stack in read_stacks():
        samples += 1
        # Start at the thread's run(): what is above it is the same for all.
        start, kind = next(((i, KINDS[f.removeprefix("myredis::")]) for i, f in enumerate(stack)
                            if f.removeprefix("myredis::") in KINDS), (0, "other"))
        threads.setdefault(kind, set()).add(thread)
        node = trees.setdefault(kind, Node())
        node.total += 1
        previous = None
        for function in stack[start:]:
            name = short(function)
            if name != previous:  # perf often lists the innermost function twice
                node = node.calls.setdefault(name, Node())
                node.total += 1
            previous = name
        node.own += 1
    if samples == 0:
        sys.exit("perf recorded nothing")

    def cores(count):
        return count / FREQUENCY / args.seconds

    print(f"\nGET, pipeline {args.pipeline}: the server used {cores(samples):.1f} cores")
    print("total = the function and everything it calls; self = the function's own code")
    for kind, tree in sorted(trees.items(), key=lambda item: -item[1].total):
        if tree.total < samples / 100:
            continue
        print(f"\n{kind.upper()} x{len(threads[kind])}: {cores(tree.total):.1f} cores\n  total    self")
        print_tree(tree, tree.total, args.min)

    if args.viewer:
        sys.stdout.flush()
        subprocess.run(["perf", "report", "-i", DATA, "--children", "--sort", "pid,symbol"])


if __name__ == "__main__":
    main()
