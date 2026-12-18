#!/usr/bin/env python3
"""Đo myredis và Redis thật bằng redis-benchmark, nhiều vòng xen kẽ nhau.

Cách dùng (từ thư mục gốc của project):

    cmake --preset release && cmake --build --preset release
    scripts/bench.py                    # đầy đủ: 5 vòng, khoảng 8 phút
    scripts/bench.py --quick            # 1 vòng, ít request: chỉ để thử nhanh
    scripts/bench.py --servers myredis  # chỉ đo myredis, ví dụ so trước/sau một thay đổi

Script tự bật hai server ở port riêng (16380 và 16379, để không đụng server
đang chạy), nạp key, đo, rồi tắt server. Kết quả in ra dạng bảng markdown để
dán vào NOTES.md; tiến độ in ra stderr.

Cách đo:
  - Mỗi vòng đo mỗi server một lần, đổi thứ tự giữa các vòng, để nhiễu nền
    (chương trình khác trên máy) ảnh hưởng đều cả hai. Bảng in median, kèm
    min–max của throughput để thấy độ nhiễu.
  - Trước khi đo, nạp gần như đủ mọi key, để GET luôn tìm thấy key.
  - Đọc thời gian CPU của tiến trình server trước và sau mỗi lần đo, chia cho
    số request: "code" là thời gian chạy code của server (user time), "kernel"
    là thời gian trong system call như read, write, kevent (system time).
  - Khi pipeline lớn mà server dùng ít hơn khoảng 90% một core, thì client
    (redis-benchmark) mới là chỗ nghẽn: con số đó không đo được server.
"""

import argparse
import csv
import os
import platform
import shutil
import socket
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

# Mỗi cấu hình: (số key, pipeline, số request mỗi lần đo). Đủ lớn để mỗi lần
# đo kéo dài vài giây.
CONFIGS = [
    (100_000, 1, 250_000),
    (100_000, 16, 3_000_000),
    (100_000, 100, 8_000_000),
    (1_000_000, 100, 8_000_000),
]
TESTS = ("set", "get")
CLIENTS = 50
PORTS = {"myredis": 16380, "redis": 16379}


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
# Server
# ---------------------------------------------------------------------------

def port_in_use(port):
    with socket.socket() as s:
        return s.connect_ex(("127.0.0.1", port)) == 0


def wait_until_ready(name, proc, port, timeout=10.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            die(f"{name} thoát ngay khi khởi động (mã {proc.returncode})")
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=1) as s:
                s.sendall(b"*1\r\n$4\r\nPING\r\n")
                if s.recv(16).startswith(b"+PONG"):
                    return
        except OSError:
            pass
        time.sleep(0.05)
    die(f"{name} không trả lời PING sau {timeout:.0f} giây")


def parse_ps_time(text):
    """'3:04.56', '02:03:04.56' hoặc '1-02:03:04.56' -> số giây."""
    days, _, rest = text.strip().rpartition("-")
    seconds = 0.0
    for part in rest.split(":"):
        seconds = seconds * 60 + float(part)
    return seconds + (int(days) * 86400 if days else 0)


def cpu_seconds(pid):
    """(user, system): thời gian CPU tiến trình đã dùng từ lúc khởi động."""
    if sys.platform.startswith("linux"):
        with open(f"/proc/{pid}/stat") as f:
            fields = f.read().rpartition(")")[2].split()
        tick = os.sysconf("SC_CLK_TCK")
        return int(fields[11]) / tick, int(fields[12]) / tick
    # macOS: utime là user time, time là user + system.
    out = subprocess.check_output(["ps", "-o", "utime=,time=", "-p", str(pid)], text=True)
    user, total = (parse_ps_time(x) for x in out.split())
    return user, total - user


def rss_mb(pid):
    out = subprocess.check_output(["ps", "-o", "rss=", "-p", str(pid)], text=True)
    return int(out) / 1024


# ---------------------------------------------------------------------------
# Đo
# ---------------------------------------------------------------------------

def redis_benchmark(port, test, requests, pipeline, keys):
    """Một lần chạy redis-benchmark. Trả về (request/s, p50 ms, p99 ms)."""
    cmd = ["redis-benchmark", "-p", str(port), "-t", test, "-n", str(requests),
           "-P", str(pipeline), "-r", str(keys), "-c", str(CLIENTS), "--csv"]
    out = subprocess.run(cmd, capture_output=True, text=True, timeout=600, check=True).stdout
    lines = out.splitlines()
    header = next((i for i, line in enumerate(lines) if line.startswith('"test"')), None)
    if header is not None:
        for row in csv.DictReader(lines[header:]):
            if row["test"] == test.upper():
                return float(row["rps"]), float(row["p50_latency_ms"]), float(row["p99_latency_ms"])
    die(f"không đọc được kết quả của redis-benchmark:\n{out}")


def fill(port, keys):
    # SET gấp 15 lần số key, chọn ngẫu nhiên: mỗi key bị sót với xác suất e^-15.
    redis_benchmark(port, "set", keys * 15, 200, keys)


def measure(pid, port, test, requests, pipeline, keys):
    user0, sys0 = cpu_seconds(pid)
    rps, p50, p99 = redis_benchmark(port, test, requests, pipeline, keys)
    user1, sys1 = cpu_seconds(pid)
    seconds = requests / rps
    return {
        "rps": rps,
        "p50": p50,
        "p99": p99,
        "user_ns": (user1 - user0) / requests * 1e9,
        "kernel_ns": (sys1 - sys0) / requests * 1e9,
        "cpu_pct": ((user1 - user0) + (sys1 - sys0)) / seconds * 100,
    }


def run_all(procs, names, rounds, scale):
    results = {}  # (số key, pipeline, lệnh, server) -> danh sách kết quả, mỗi vòng một
    memory = {}   # số key -> {server: MB}
    total = len(CONFIGS) * rounds * len(TESTS) * len(names)
    done = 0
    filled = None
    for keys, pipeline, requests in CONFIGS:
        requests //= scale
        if keys != filled:
            log(f"Nạp {human(keys)} key...")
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
                    log(f"[{done}/{total}] {human(keys)} key, pipeline {pipeline}, "
                        f"{test.upper()}, {name}: {human(m['rps'])} request/s")
    return results, memory


# ---------------------------------------------------------------------------
# Báo cáo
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
    return f"{cpu}, {os.cpu_count()} core, {os_name}"


def report(results, memory, names, rounds):
    print(f"Máy: {machine()}")
    if "redis" in names:
        version = subprocess.run(["redis-server", "--version"], capture_output=True, text=True).stdout
        print(f"Redis: {version.split('v=')[1].split()[0]}, tắt persistence")
    print(f"{CLIENTS} client, value 3 byte. Mỗi ô là median của {rounds} vòng.\n")

    print("| Số key | Pipeline | Lệnh | Server | request/s | min–max | p50 (ms) | p99 (ms) "
          "| CPU code (ns/req) | CPU kernel (ns/req) | CPU server |")
    print("|---|---|---|---|---|---|---|---|---|---|---|")
    client_bound = []
    for (keys, pipeline, test, name), runs in results.items():
        def med(field):
            return statistics.median(run[field] for run in runs)
        rps = [run["rps"] for run in runs]
        print(f"| {human(keys)} | {pipeline} | {test.upper()} | {name} | {human(med('rps'))} "
              f"| {human(min(rps))}–{human(max(rps))} | {med('p50'):.2f} | {med('p99'):.2f} "
              f"| {med('user_ns'):.0f} | {med('kernel_ns'):.0f} | {med('cpu_pct'):.0f}% |")
        if pipeline > 1 and med("cpu_pct") < 90:
            client_bound.append(f"{name}, {human(keys)} key, pipeline {pipeline}, {test.upper()}")

    print("\nBộ nhớ (RSS, MB) sau khi nạp key:\n")
    print("| Số key | " + " | ".join(names) + " |")
    print("|---" * (len(names) + 1) + "|")
    for keys, by_server in memory.items():
        print(f"| {human(keys)} | " + " | ".join(f"{by_server[n]:.1f}" for n in names) + " |")

    if client_bound:
        print("\nServer dùng dưới 90% một core, nên có thể client mới là chỗ nghẽn:")
        for line in client_bound:
            print(f"- {line}")


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--servers", default="myredis,redis",
                        help="server cần đo, cách nhau bởi dấu phẩy (mặc định: myredis,redis)")
    parser.add_argument("--rounds", type=int, default=5, help="số vòng mỗi cấu hình (mặc định: 5)")
    parser.add_argument("--quick", action="store_true",
                        help="1 vòng, ít request hơn 5 lần: chỉ để thử nhanh")
    parser.add_argument("--myredis", type=Path, default=ROOT / "build" / "release" / "myredis",
                        help="file chạy myredis cần đo (mặc định: build/release/myredis)")
    args = parser.parse_args()

    names = [n.strip() for n in args.servers.split(",") if n.strip()]
    if not names or any(n not in PORTS for n in names):
        die("--servers chỉ nhận myredis và/hoặc redis")
    rounds = 1 if args.quick else args.rounds
    scale = 5 if args.quick else 1

    for tool in ["redis-benchmark"] + (["redis-server"] if "redis" in names else []):
        if not shutil.which(tool):
            die(f"không tìm thấy {tool}: cài bằng brew install redis")
    if "myredis" in names and not args.myredis.exists():
        die(f"không có {args.myredis}: chạy cmake --preset release && cmake --build --preset release")
    for name in names:
        if port_in_use(PORTS[name]):
            die(f"port {PORTS[name]} đang có chương trình khác dùng")

    with tempfile.TemporaryDirectory() as tmp:
        commands = {
            "myredis": [str(args.myredis), "--port", str(PORTS["myredis"])],
            "redis": ["redis-server", "--port", str(PORTS["redis"]), "--bind", "127.0.0.1",
                      "--save", "", "--appendonly", "no", "--dir", tmp],
        }
        procs = {}
        try:
            for name in names:
                procs[name] = subprocess.Popen(commands[name], stdout=subprocess.DEVNULL,
                                               stderr=subprocess.DEVNULL)
                wait_until_ready(name, procs[name], PORTS[name])
            results, memory = run_all(procs, names, rounds, scale)
        except KeyboardInterrupt:
            die("dừng giữa chừng")
        finally:
            for proc in procs.values():
                proc.terminate()
            for proc in procs.values():
                proc.wait()

    report(results, memory, names, rounds)


if __name__ == "__main__":
    main()
