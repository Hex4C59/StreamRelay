#!/usr/bin/env python3
"""M3.2 benchmark orchestrator for StreamRelay.

Collects host/kernel/ulimit metadata, calculates theoretical egress bandwidth,
manages Origin (and optional Edge) server processes, samples /proc/<pid> CPU/RSS/FD,
runs streamrelay_loadtest across scenarios, and writes JSON + Markdown summary.
"""
import argparse
import json
import os
import platform
import re
import resource
import selectors
import signal
import subprocess
import sys
import tempfile
import threading
import time

HOST = "127.0.0.1"


def read_first_line(path, default="unknown"):
    try:
        with open(path, "r", encoding="utf-8") as f:
            return f.readline().strip()
    except OSError:
        return default


def collect_env_info():
    cpu_model = "unknown"
    try:
        with open("/proc/cpuinfo", "r", encoding="utf-8") as f:
            for line in f:
                if line.lower().startswith("model name"):
                    cpu_model = line.split(":", 1)[1].strip()
                    break
    except OSError:
        pass
    mem_total_mb = 0
    try:
        with open("/proc/meminfo", "r", encoding="utf-8") as f:
            for line in f:
                if line.startswith("MemTotal:"):
                    mem_total_mb = int(line.split()[1]) // 1024
                    break
    except OSError:
        pass
    soft_nofile, hard_nofile = resource.getrlimit(resource.RLIMIT_NOFILE)
    somaxconn = read_first_line("/proc/sys/net/core/somaxconn")
    return {
        "cpu_model": cpu_model,
        "cpu_cores": os.cpu_count() or 1,
        "mem_total_mb": mem_total_mb,
        "kernel": platform.release(),
        "os": platform.platform(),
        "ulimit_nofile_soft": soft_nofile,
        "ulimit_nofile_hard": hard_nofile,
        "somaxconn": somaxconn,
    }


def ensure_nofile_limit(min_needed=4096):
    soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    if soft < min_needed:
        target = min(max(min_needed, soft), hard) if hard != resource.RLIM_INFINITY else min_needed
        try:
            resource.setrlimit(resource.RLIMIT_NOFILE, (target, hard))
        except OSError:
            pass
    return resource.getrlimit(resource.RLIMIT_NOFILE)


def sample_proc(pid):
    try:
        with open(f"/proc/{pid}/stat", "r", encoding="utf-8") as f:
            raw = f.read()
        rparen = raw.rfind(")")
        fields = raw[rparen + 2:].split()
        utime = int(fields[11])
        stime = int(fields[12])
        rss_kb = 0
        with open(f"/proc/{pid}/status", "r", encoding="utf-8") as f:
            for line in f:
                if line.startswith("VmRSS:"):
                    rss_kb = int(line.split()[1])
                    break
        try:
            fd_count = len(os.listdir(f"/proc/{pid}/fd"))
        except OSError:
            fd_count = 0
        return utime + stime, rss_kb / 1024.0, fd_count
    except (OSError, ValueError, IndexError):
        return None


class ProcMonitor:
    def __init__(self, pid):
        self.pid = pid
        self.clk_tck = os.sysconf(os.sysconf_names["SC_CLK_TCK"])
        self._stop = threading.Event()
        self._thread = threading.Thread(target=self._run, daemon=True)
        self.cpu_samples = []
        self.rss_samples = []
        self.fd_samples = []

    def start(self):
        self._thread.start()

    def stop(self):
        self._stop.set()
        self._thread.join(timeout=3)

    def _run(self):
        prev = sample_proc(self.pid)
        prev_t = time.monotonic()
        while not self._stop.wait(0.5):
            cur = sample_proc(self.pid)
            cur_t = time.monotonic()
            if cur is None:
                break
            if prev is not None:
                dt = cur_t - prev_t
                if dt > 0:
                    dcpu = (cur[0] - prev[0]) / float(self.clk_tck)
                    self.cpu_samples.append((dcpu / dt) * 100.0)
            self.rss_samples.append(cur[1])
            self.fd_samples.append(cur[2])
            prev, prev_t = cur, cur_t

    def summary(self):
        def stats(arr):
            if not arr:
                return {"avg": 0.0, "peak": 0.0}
            return {
                "avg": round(sum(arr) / len(arr), 2),
                "peak": round(max(arr), 2),
            }
        return {
            "cpu_pct": stats(self.cpu_samples),
            "rss_mib": stats(self.rss_samples),
            "open_fds_peak": int(max(self.fd_samples)) if self.fd_samples else 0,
        }


def wait_ready(proc, is_edge=False):
    with selectors.DefaultSelector() as sel:
        sel.register(proc.stdout, selectors.EVENT_READ)
        if not sel.select(timeout=10):
            raise TimeoutError("server did not emit READY")
    line = proc.stdout.readline()
    if is_edge:
        pat = b"READY http" + rb"://" + HOST.replace(".", r"\.").encode() + rb":(\d+)\n"
        m = re.fullmatch(pat, line)
        if not m:
            raise AssertionError(f"unexpected edge READY: {line!r}")
        return None, int(m[1])
    pat = (
        rb"READY rtmp://" + HOST.replace(".", r"\.").encode() + rb":(\d+) "
        + b"http" + rb"://" + HOST.replace(".", r"\.").encode() + rb":(\d+)\n"
    )
    m = re.fullmatch(pat, line)
    if not m:
        raise AssertionError(f"unexpected origin READY: {line!r}")
    return int(m[1]), int(m[2])


def drain_pipe(pipe, lines_out):
    try:
        for raw in iter(pipe.readline, b""):
            lines_out.append(raw.decode("utf-8", errors="replace"))
    except OSError:
        pass


def stop_proc(proc):
    if proc and proc.poll() is None:
        proc.send_signal(signal.SIGTERM)
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=5)


def run_scenario(server_bin, loadtest_bin, workers, spec):
    name = spec["name"]
    is_edge = spec.get("edge_origin", False)
    theo_mbps = spec["viewers"] * spec["bitrate_kbps"] / 1000.0
    print(f"\n=== Scenario: {name} ===")
    print(
        f"Theoretical egress: {theo_mbps:.2f} Mbps ({theo_mbps / 8.0:.2f} MB/s) | "
        f"streams={spec['streams']} viewers={spec['viewers']} bitrate={spec['bitrate_kbps']}kbps "
        f"slow_ratio={spec.get('slow_ratio', 0.0)} duration={spec['duration_sec']}s"
    )

    origin_proc = None
    edge_proc = None
    origin_err = []
    edge_err = []
    origin_mon = None
    edge_mon = None
    try:
        origin_proc = subprocess.Popen(
            [server_bin, "--role", "origin", "--port", "0", "--http-port", "0",
             "--workers", str(workers)],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, bufsize=0,
        )
        rtmp_port, origin_http_port = wait_ready(origin_proc, is_edge=False)
        t_o = threading.Thread(target=drain_pipe, args=(origin_proc.stderr, origin_err), daemon=True)
        t_o.start()
        origin_mon = ProcMonitor(origin_proc.pid)
        origin_mon.start()

        target_http_port = origin_http_port
        if is_edge:
            edge_proc = subprocess.Popen(
                [server_bin, "--role", "edge", "--origin", f"{HOST}:{origin_http_port}",
                 "--http-port", "0", "--workers", str(workers)],
                stdout=subprocess.PIPE, stderr=subprocess.PIPE, bufsize=0,
            )
            _, edge_http_port = wait_ready(edge_proc, is_edge=True)
            t_e = threading.Thread(target=drain_pipe, args=(edge_proc.stderr, edge_err), daemon=True)
            t_e.start()
            edge_mon = ProcMonitor(edge_proc.pid)
            edge_mon.start()
            target_http_port = edge_http_port

        with tempfile.TemporaryDirectory() as tmpdir:
            json_path = os.path.join(tmpdir, f"{name}.json")
            cmd = [
                loadtest_bin,
                "--rtmp-host", HOST, "--rtmp-port", str(rtmp_port),
                "--http-host", HOST, "--http-port", str(target_http_port),
                "--streams", str(spec["streams"]),
                "--viewers", str(spec["viewers"]),
                "--bitrate-kbps", str(spec["bitrate_kbps"]),
                "--fps", str(spec.get("fps", 30)),
                "--gop-sec", str(spec.get("gop_sec", 2)),
                "--connect-rate", str(spec["connect_rate"]),
                "--duration-sec", str(spec["duration_sec"]),
                "--slow-ratio", str(spec.get("slow_ratio", 0.0)),
                "--slow-rate-kbps", str(spec.get("slow_rate_kbps", 64)),
                "--reader-threads", str(spec.get("reader_threads", 4)),
                "--json-out", json_path,
            ]
            res = subprocess.run(cmd, capture_output=True, text=True, timeout=spec["duration_sec"] + 60)
            if res.returncode != 0:
                raise RuntimeError(f"loadtest failed ({res.returncode}): {res.stderr}")
            with open(json_path, "r", encoding="utf-8") as f:
                lt_data = json.load(f)

        if edge_mon:
            edge_mon.stop()
        if origin_mon:
            origin_mon.stop()
        stop_proc(edge_proc)
        stop_proc(origin_proc)

        edge_starts = sum(1 for line in edge_err if "EDGE_RELAY_START" in line) if is_edge else 0
        edge_stops = sum(1 for line in edge_err if "EDGE_RELAY_STOP" in line) if is_edge else 0

        result = {
            "name": name,
            "edge_origin": is_edge,
            "loadtest": lt_data,
            "origin_metrics": origin_mon.summary() if origin_mon else {},
            "edge_metrics": edge_mon.summary() if edge_mon else None,
            "upstream_relay_starts": edge_starts if is_edge else 0,
            "upstream_relay_stops": edge_stops if is_edge else 0,
        }
        c = lt_data["connections"]
        ttff = lt_data["latency_ms"]["ttff"]
        srv_m = result["edge_metrics"] if is_edge else result["origin_metrics"]
        print(
            f"Result: steady_active={c['steady_active_min']}/{c['steady_active_avg']:.1f}/{c['steady_active_max']} "
            f"actual={lt_data['actual_egress_mbps']:.2f} Mbps "
            f"TTFF(P50/P95/P99)={ttff['p50']:.1f}/{ttff['p95']:.1f}/{ttff['p99']:.1f} ms "
            f"CPU(avg/peak)={srv_m['cpu_pct']['avg']}%/{srv_m['cpu_pct']['peak']}% "
            f"RSS(peak)={srv_m['rss_mib']['peak']} MiB "
            f"FD(peak)={srv_m['open_fds_peak']} "
            f"early_drop(norm/slow)={c['normal_early_disconnects']}/{c['slow_early_disconnects']}"
            + (f" upstream_starts={edge_starts}" if is_edge else "")
        )
        return result
    finally:
        if edge_mon:
            edge_mon.stop()
        if origin_mon:
            origin_mon.stop()
        stop_proc(edge_proc)
        stop_proc(origin_proc)


def main():
    parser = argparse.ArgumentParser(description="Run M3.2 StreamRelay capacity benchmarks.")
    parser.add_argument("--server", required=True, help="Path to streamrelay binary")
    parser.add_argument("--loadtest", required=True, help="Path to streamrelay_loadtest binary")
    parser.add_argument("--workers", type=int, default=4, help="Server worker thread count")
    parser.add_argument("--viewers", type=int, default=1000, help="Target concurrent viewers")
    parser.add_argument("--bitrate-kbps", type=int, default=1000, help="Synthetic stream bitrate")
    parser.add_argument("--connect-rate", type=float, default=250.0, help="Viewer ramp-up rate/s")
    parser.add_argument("--duration-sec", type=int, default=20, help="Steady-state duration")
    parser.add_argument("--reader-threads", type=int, default=4, help="Loadtest epoll threads")
    parser.add_argument("--json-out", default="", help="Output JSON report path")
    parser.add_argument(
        "--scenarios",
        default="single_1000,multi_stream,slow_mix,edge_origin_1000",
        help="Comma-separated scenarios to run",
    )
    args = parser.parse_args()

    soft, hard = ensure_nofile_limit(max(4096, args.viewers * 3 + 512))
    env = collect_env_info()
    print(
        f"Environment: {env['cpu_model']} ({env['cpu_cores']} cores), "
        f"RAM={env['mem_total_mb']} MiB, kernel={env['kernel']}, "
        f"ulimit -n={soft}/{hard}, somaxconn={env['somaxconn']}"
    )

    all_specs = {
        "single_1000": {
            "name": "single_1000",
            "streams": 1,
            "viewers": args.viewers,
            "bitrate_kbps": args.bitrate_kbps,
            "connect_rate": args.connect_rate,
            "duration_sec": args.duration_sec,
            "reader_threads": args.reader_threads,
        },
        "multi_stream": {
            "name": "multi_stream",
            "streams": 10,
            "viewers": args.viewers,
            "bitrate_kbps": args.bitrate_kbps,
            "connect_rate": args.connect_rate,
            "duration_sec": max(10, args.duration_sec - 5),
            "reader_threads": args.reader_threads,
        },
        "slow_mix": {
            "name": "slow_mix",
            "streams": 1,
            "viewers": args.viewers,
            "bitrate_kbps": args.bitrate_kbps,
            "slow_ratio": 0.05,
            "slow_rate_kbps": 64,
            "connect_rate": args.connect_rate,
            "duration_sec": args.duration_sec,
            "reader_threads": args.reader_threads,
        },
        "edge_origin_1000": {
            "name": "edge_origin_1000",
            "edge_origin": True,
            "streams": 1,
            "viewers": args.viewers,
            "bitrate_kbps": args.bitrate_kbps,
            "connect_rate": args.connect_rate,
            "duration_sec": args.duration_sec,
            "reader_threads": args.reader_threads,
        },
    }

    selected = [s.strip() for s in args.scenarios.split(",") if s.strip()]
    results = []
    for key in selected:
        if key not in all_specs:
            print(f"ERROR: unknown scenario {key}", file=sys.stderr)
            return 2
        results.append(run_scenario(args.server, args.loadtest, args.workers, all_specs[key]))

    report = {
        "timestamp": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
        "server_workers": args.workers,
        "environment": env,
        "scenarios": results,
    }
    if args.json_out:
        with open(args.json_out, "w", encoding="utf-8") as f:
            json.dump(report, f, indent=2)
        print(f"\nSaved JSON report to {args.json_out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
