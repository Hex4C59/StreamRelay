"""Opt-in Linux LAN check. Run both roles in a fresh, private shared directory.

python3 tests/cross_host_tls_test.py SERVER origin|edge RUN_DIR ORIGIN_IP EDGE_IP
Only the gateway and its TLS test control channel listen outside loopback.
"""

from __future__ import annotations

import argparse
import hashlib
import ipaddress
import json
import os
import secrets
import select
import socket
import ssl
import subprocess
import tempfile
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack, contextmanager
from pathlib import Path
from urllib.parse import quote, urljoin

from tls_relay_process_test import read_ready, socket_count
from tls_test_support import temporary_test_certificates
import access_process_test as media  # Consumes SERVER and exposes the RTMP/FLV test client.


KEY = "__defaultVhost__/live/demo"
NAME = "origin.test"
FLV = "/live/demo.flv"
PLAYLIST = "/live/demo.m3u8"


def check(condition, message):
    if not condition:
        raise AssertionError(message)


def wait_until(predicate, timeout, message):
    deadline = time.monotonic() + timeout
    while not predicate():
        check(time.monotonic() < deadline, message)
        time.sleep(0.05)


@contextmanager
def service(arguments, env, tokens):
    clean = {k: v for k, v in os.environ.items() if not k.startswith("STREAMRELAY_")}
    with tempfile.TemporaryFile() as errors:
        proc = subprocess.Popen([media.SERVER, *arguments], env={**clean, **env},
                                stdout=subprocess.PIPE, stderr=errors, bufsize=0)
        try:
            yield proc
            check(proc.poll() is None, "service exited during the test")
        finally:
            if proc.poll() is None:
                proc.terminate()
            try:
                output, _ = proc.communicate(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.communicate()
                raise
            errors.seek(0)
            logs = output + errors.read()
            check(all(token.encode() not in logs for token in tokens), "credential in service log")
            if b"CLOSE " in logs or proc.returncode:
                print(json.dumps({"exit": proc.returncode, "closes": logs.count(b"CLOSE "),
                                  "timeouts": logs.count(b"_timeout"),
                                  "relay_starts": logs.count(b"EDGE_RELAY_START"),
                                  "relay_stops": logs.count(b"EDGE_RELAY_STOP")}), flush=True)
        check(proc.returncode == 0, "service failed during shutdown")


def publish(sock, stop):
    tags = media.load_fixture_flv_tags()
    period = max(ts for _, ts, _ in tags) + 40
    start = time.monotonic()
    offset = 0
    while not stop.is_set():
        for kind, ts, payload in tags:
            if offset and (kind == 18 or payload[:2] in (b"\x17\x00", b"\xaf\x00")):
                continue
            if stop.wait(max(0, start + (offset + ts) / 1000 - time.monotonic())):
                return
            sock.sendall(media.rtmp_chunk(6 if kind == 9 else 4, kind, 1, payload, ts=offset + ts))
        offset += period


class Gateway:
    """Single-stream TLS terminator. A second simultaneous pull fails the check."""

    def __init__(self, args, certs, http, control, secret, relay):
        self.args = args
        self.http = http
        self.control = control
        self.secret = secret
        self.relay = relay.encode()
        self.certs = certs
        self.context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        self.context.load_cert_chain(str(certs.server_cert), str(certs.server_key))
        self.context.sni_callback = self.record_name
        self.sni = None
        self.cut = None
        self.stats = dict(valid_pulls=0, denied=0, name_failures=0, ca_failures=0,
                          expired_failures=0, plain_probes=0,
                          subscribers=[], tls=[], http_bytes=[])

    def record_name(self, conn, name, context):
        self.sni = name

    def subscribers(self, expected):
        def matches():
            status, state = media.control(self.control, "GET",
                                          "/control/v1/streams?stream_key=" + quote(KEY, safe=""),
                                          token=self.secret)
            return status == 200 and state["ready"] and state["subscribers"] == expected

        wait_until(matches, 3, f"expected {expected} active Origin subscribers")
        self.stats["subscribers"].append(expected)

    def serve(self, listener, signals, publisher):
        deadline = time.monotonic() + 100
        mode = b""
        while True:
            check(time.monotonic() < deadline, "Edge test timed out")
            check(not publisher.done(), "publisher stopped early")
            ready = select.select([listener, signals], [], [], 0.1)[0]
            if signals in ready:
                command = signals.recv(1)
                if command == b"D":
                    break
                check((mode, command) in ((b"", b"A"), (b"A", b"E"), (b"E", b"P")),
                      "unexpected test control command")
                mode = command
                if mode == b"E":
                    self.context.load_cert_chain(str(self.certs.expired_cert),
                                                 str(self.certs.directory / "expired.key"))
                signals.sendall(command)
            if listener not in ready:
                continue
            raw, peer = listener.accept()
            with raw:
                if peer[0] != self.args.edge_ip:
                    continue
                raw.settimeout(3)
                check(raw.recv(2, socket.MSG_PEEK | socket.MSG_WAITALL) == b"\x16\x03",
                      "unexpected non-TLS request on the LAN")
                if mode == b"P":
                    probe = raw.recv(16384)
                    check(self.relay not in probe and b"GET " not in probe, "plaintext fallback")
                    self.stats["plain_probes"] += 1
                    raw.sendall(b"HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\n\r\n")
                    continue
                self.sni = None
                try:
                    conn = self.context.wrap_socket(raw, server_side=True)
                except ssl.SSLError as exc:
                    if mode == b"A":
                        check(self.sni == NAME and exc.reason == "TLSV1_ALERT_UNKNOWN_CA",
                              f"unexpected CA failure: {exc.reason}")
                        self.stats["ca_failures"] += 1
                    elif mode == b"E":
                        check(self.sni == NAME and exc.reason == "SSLV3_ALERT_CERTIFICATE_EXPIRED",
                              f"unexpected expiry failure: {exc.reason}")
                        self.stats["expired_failures"] += 1
                    else:
                        check(self.sni == "mismatch.test", "unexpected handshake failure")
                        self.stats["name_failures"] += 1
                    continue
                with conn:
                    check(not mode and self.sni == NAME, "unexpected successful handshake")
                    self.forward(listener, signals, conn, deadline)
        self.subscribers(0)
        check(self.stats["valid_pulls"] == 2 and self.stats["denied"] == 1,
              f"unexpected Origin request count: {self.stats}")
        check(all(self.stats[k] for k in ("name_failures", "ca_failures",
                                         "expired_failures", "plain_probes")),
              "negative test did not reach the gateway")
        return self.stats

    def forward(self, listener, signals, conn, deadline):
        request = bytearray()
        while b"\r\n\r\n" not in request:
            part = conn.recv(4096)
            check(part and len(request) + len(part) <= 8192, "invalid relay request")
            request.extend(part)
        check(request.startswith(b"GET /live/demo.flv HTTP/1.1\r\n"), "unexpected relay path")
        headers = [h for h in request.split(b"\r\n") if h.startswith(b"X-Relay-Token: ")]
        check(len(headers) == 1, "expected one relay header")
        valid = headers[0] == b"X-Relay-Token: " + self.relay
        with socket.create_connection(self.http, timeout=3) as origin:
            origin.sendall(request)
            first = bytearray()
            while b"\r\n\r\n" not in first:
                block = origin.recv(16384)
                check(block and len(first) < 32768, "invalid Origin response")
                first.extend(block)
            if not valid:
                check(first.startswith(b"HTTP/1.1 403 "), "invalid ticket accepted by Origin")
                self.stats["denied"] += 1
                conn.sendall(first)
                return
            check(first.startswith(b"HTTP/1.1 200 "), "Origin denied valid ticket")
            self.stats["valid_pulls"] += 1
            number = self.stats["valid_pulls"]
            check(number <= 2, "unexpected extra pull")
            self.stats["tls"].append([self.sni, conn.version(), conn.cipher()[0]])
            self.subscribers(1)
            started = time.monotonic()
            conn.sendall(first)
            if number == 2:
                self.stats["retry_ms"] = round((time.monotonic() - self.cut) * 1000, 2)
                signals.sendall(b"R")
            sent = len(first)
            while time.monotonic() < deadline:
                ready = select.select([listener, conn, origin, signals], [], [], 0.1)[0]
                check(listener not in ready, "concurrent upstream connections")
                if conn in ready:
                    check(number == 2 and not conn.recv(1), "unexpected Edge disconnect or data")
                    self.stats["http_bytes"].append(sent)
                    return
                if origin in ready:
                    block = origin.recv(65536)
                    check(block, "Origin ended the stream")
                    conn.sendall(block)
                    sent += len(block)
                if signals in ready:
                    check(number == 1 and signals.recv(1) == b"C", "unexpected cut request")
                    self.subscribers(1)
                    self.stats["http_bytes"].append(sent)
                    self.cut = time.monotonic()
                    elapsed = self.cut - started
                    self.stats["initial_pull_s"] = round(elapsed, 4)
                    self.stats["initial_pull_kbps"] = round(sent * 8 / elapsed / 1000, 2)
                    return  # Close only the first TLS socket while the HLS lease is live.
            raise TimeoutError("gateway deadline exceeded")


def run_origin(args):
    check(not any(args.run.iterdir()), "use a fresh empty run directory")
    secret, publish_token, relay = (secrets.token_hex(24) for _ in range(3))
    with socket.socket() as probe:
        probe.bind((media.HOST, 0))
        control = probe.getsockname()
    command = ["--rtmp", "--port", "0", "--http-port", "0", "--control-port", str(control[1])]
    with service(command, {"STREAMRELAY_CONTROL_TOKEN": secret}, [secret, publish_token, relay]) as proc:
        rtmp, http = media.ready(proc)
        for purpose, token in (("publish", publish_token), ("relay", relay)):
            status, _ = media.control(control, "POST", "/control/v1/grants", {
                "stream_key": KEY, "token": token, "purpose": purpose,
                "expires_at_ms": int(time.time() * 1000) + 150000}, token=secret)
            check(status == 200, "grant registration failed")
        with temporary_test_certificates() as certs, socket.socket() as listener, socket.socket() as sync, \
                socket.create_connection(rtmp, timeout=3) as pub, ThreadPoolExecutor(1) as pool:
            media.rtmp_open_stream(pub, "live")
            reply = media.rtmp_send_publish(pub, "demo?token=" + publish_token)
            check(b"NetStream.Publish.Start" in reply, "publish rejected")
            stop = threading.Event()
            publisher = pool.submit(publish, pub, stop)
            try:
                gateway = Gateway(args, certs, http, control, secret, relay)
                gateway.subscribers(0)
                listener.bind((args.origin_ip, 0))
                listener.listen(8)
                # NFS metadata visibility must not affect fault injection or retry timing.
                sync.bind((args.origin_ip, 0))
                sync.listen(1)
                sync.settimeout(45)
                (args.run / "ca.pem").write_bytes(certs.ca_cert.read_bytes())
                nonce = secrets.token_hex(24)
                manifest = dict(port=listener.getsockname()[1], nonce=nonce, binary=args.digest,
                                origin=args.origin_ip, edge=args.edge_ip, sync=sync.getsockname()[1])
                (args.run / "pending").write_text(json.dumps(manifest), encoding="ascii")
                (args.run / "pending").rename(args.run / "ready")
                raw, peer = sync.accept()
                with raw:
                    check(peer[0] == args.edge_ip, "unexpected test peer")
                    raw.settimeout(6)
                    with gateway.context.wrap_socket(raw, server_side=True) as signals:
                        check(secrets.compare_digest(media.recv_exact(signals, len(nonce)), nonce.encode()),
                              "test peer did not present the run nonce")
                        signals.settimeout(6)
                        signals.sendall(relay.encode())
                        return gateway.serve(listener, signals, publisher)
            finally:
                stop.set()
                publisher.result(timeout=5)
                for name in ("pending", "ready", "ca.pem"):
                    (args.run / name).unlink(missing_ok=True)


def first_frames(addr, stack, count):
    tags = media.load_fixture_flv_tags()
    configs = {v for k, _, v in tags if k == 9 and v.startswith(b"\x17\x00")}
    idrs = {v for k, _, v in tags if k == 9 and v.startswith(b"\x17\x01")}
    readers = {}
    starts = {}
    times = {}
    for _ in range(count):
        start = time.monotonic()
        sock = stack.enter_context(media.raw_http_get(addr, FLV, timeout=5))
        starts[sock] = start
        readers[sock] = media.FlvChunkedReader(sock)
    while len(times) < count:
        check(time.monotonic() - min(starts.values()) < 6, "missing first keyframe")
        for sock in select.select(list(readers), [], [], 0.1)[0]:
            reader = readers[sock]
            reader.feed(sock.recv(65536))
            check(not reader.done, "viewer closed before first frame")
            if sock not in times and len(reader.video_tags) >= 2:
                check(reader.video_tags[0][1] in configs and reader.video_tags[1][1] in idrs,
                      "AVC config or first IDR differs from fixture")
                times[sock] = round((time.monotonic() - starts[sock]) * 1000, 2)
    return readers, [times[s] for s in readers]


def measure(readers):
    counts = dict.fromkeys(readers, 0)
    initial = {sock: len(r.video_tags) for sock, r in readers.items()}
    start = time.monotonic()
    while True:
        remaining = start + 5 - time.monotonic()
        if remaining <= 0:
            break
        for sock in select.select(list(readers), [], [], remaining)[0]:
            data = sock.recv(65536)
            counts[sock] += len(data)
            readers[sock].feed(data)
            check(not readers[sock].done, "FLV viewer lost during measurement")
    elapsed = time.monotonic() - start
    check(all(len(r.video_tags) > initial[s] for s, r in readers.items()), "stalled viewer")
    return dict(seconds=round(elapsed, 4), viewer_bytes=list(counts.values()),
                viewer_kbps=[round(n * 8 / elapsed / 1000, 2) for n in counts.values()])


def hls(addr):
    status, playlist = media.http_get(addr, PLAYLIST)
    check(status == 200 and playlist.startswith(b"#EXTM3U"), "HLS playlist missing")
    segments = [s for s in playlist.decode("ascii").splitlines() if s.endswith(".ts")]
    check(segments, "no HLS segment")
    status, data = media.http_get(addr, urljoin(PLAYLIST, segments[-1]))
    check(status == 200 and data and len(data) % 188 == 0 and
          all(b == 0x47 for b in data[::188]), "invalid TS segment")
    return len(data)


def viewer_ends(readers):
    endings = []
    for sock, reader in readers.items():
        deadline = time.monotonic() + 5
        while True:
            left = deadline - time.monotonic()
            check(left > 0, "old viewer remained connected after upstream loss")
            sock.settimeout(left)
            data = sock.recv(65536)
            if not data:
                break
            check(not reader.done, "bytes after HTTP chunk terminator")
            reader.feed(data)
        endings.append(dict(terminator=reader.done, http_pending=len(reader.http_buf),
                            flv_pending=len(reader.flv_buf), tags=reader.tag_count))
    return endings


def run_edge(args):
    wait_until((args.run / "ready").exists, 45, "Origin did not start")
    manifest = json.loads((args.run / "ready").read_text(encoding="ascii"))
    check(manifest["binary"] == args.digest and manifest["origin"] == args.origin_ip and
          manifest["edge"] == args.edge_ip, "test peers or binaries differ")
    ca = args.run / "ca.pem"

    @contextmanager
    def edge(name=NAME, token=None, trust=ca):
        token = token or relay
        command = ["--role", "edge", "--origin", f"{args.origin_ip}:{manifest['port']}",
                   "--origin-tls", "--origin-ca", str(trust),
                   "--origin-server-name", name, "--origin-grace-ms", "500", "--http-port", "0"]
        with service(command, {"STREAMRELAY_ORIGIN_RELAY_TOKEN": token}, [relay, token]) as proc:
            addr = (media.HOST, read_ready(proc))
            baseline = socket_count(proc.pid)
            yield addr, proc, baseline
            wait_until(lambda: socket_count(proc.pid) == baseline, 3, "leaked Edge sockets")

    result = {}
    context = ssl.create_default_context(cafile=str(ca))
    with socket.create_connection((args.origin_ip, manifest["sync"]), timeout=6) as raw, \
            context.wrap_socket(raw, server_hostname=NAME) as signals:
        signals.sendall(manifest["nonce"].encode())
        relay = media.recv_exact(signals, 48).decode("ascii")
        signals.settimeout(6)
        with edge() as (addr, proc, baseline):
            with ExitStack() as stack:
                readers, result["first_idr_ms"] = first_frames(addr, stack, 3)
                result.update(measure(readers))
                result["ts_bytes"] = hls(addr)
                signals.sendall(b"C")
                result["ends"] = viewer_ends(readers)
            check(signals.recv(1) == b"R", "no autonomous retry during HLS lease")
            with ExitStack() as stack:
                _, result["new_viewer_idr_ms"] = first_frames(addr, stack, 1)
            wait_until(lambda: socket_count(proc.pid) == baseline, 16, "upstream not released")
            result["sockets_before_after"] = [baseline, socket_count(proc.pid)]
        with edge(token=secrets.token_hex(24)) as (addr, _, _):
            result["denied"] = [media.http_get(addr, FLV, timeout=7)[0] for _ in range(2)]
            check(result["denied"] == [503, 503], "relay denial did not trigger cooldown")
        with tempfile.TemporaryDirectory(prefix="streamrelay-untrusted-") as tmp:
            # A different issuer DN avoids testing a conflicting key under the same CA name.
            unrelated = Path(tmp) / "unrelated-ca.pem"
            subprocess.run(["openssl", "req", "-newkey", "rsa:2048", "-nodes", "-x509",
                            "-days", "2", "-subj", "/CN=Unrelated Test CA",
                            "-keyout", os.devnull, "-out", str(unrelated)],
                           check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            for scenario, command in (("wrong_name", b""), ("untrusted", b"A"),
                                      ("expired", b"E"), ("plaintext", b"P")):
                if command:
                    signals.sendall(command)
                    check(signals.recv(1) == command, "failed to change gateway mode")
                name = "mismatch.test" if scenario == "wrong_name" else NAME
                trust = unrelated if scenario == "untrusted" else ca
                with edge(name, trust=trust) as (addr, _, _):
                    status, data = media.http_get(addr, FLV, timeout=8)
                    check(status in (503, 504) and relay.encode() not in data and b"FLV\x01" not in data,
                          "unexpected TLS failure response")
                    result[scenario] = status
        signals.sendall(b"D")
        check(all(e["terminator"] and not e["http_pending"] and not e["flv_pending"]
                  for e in result["ends"]), f"incomplete viewer stream: {result}")
        return result


def main():
    parser = argparse.ArgumentParser(usage=__doc__)
    parser.add_argument("role", choices=("origin", "edge"))
    parser.add_argument("run", type=Path)
    parser.add_argument("origin_ip")
    parser.add_argument("edge_ip")
    args = parser.parse_args()
    os.umask(0o077)
    info = args.run.stat()
    check(info.st_uid == os.getuid() and info.st_mode & 0o077 == 0, "run directory must be private")
    for host in (args.origin_ip, args.edge_ip):
        ip = ipaddress.IPv4Address(host)
        check(ip.is_private and not ip.is_unspecified and not ip.is_multicast, "use private unicast")
    check(args.origin_ip != args.edge_ip, "use distinct addresses")
    args.digest = hashlib.sha256(Path(media.SERVER).read_bytes()).hexdigest()
    metrics = run_origin(args) if args.role == "origin" else run_edge(args)
    print(json.dumps(dict(role=args.role, binary=args.digest, **metrics), sort_keys=True))


if __name__ == "__main__":
    main()
