"""TLS Origin -> Edge HTTP-FLV process smoke test."""

from __future__ import annotations

import os
import re
import selectors
import signal
import socket
import ssl
import struct
import subprocess
import sys
import threading
import time
from pathlib import Path

from tls_test_support import temporary_test_certificates


SERVER = sys.argv[1]
HOST = "127.0.0.1"


def flv_tag(tag_type: int, timestamp: int, payload: bytes) -> bytes:
    size = len(payload)
    header = bytes((tag_type, (size >> 16) & 0xFF, (size >> 8) & 0xFF, size & 0xFF,
                    (timestamp >> 16) & 0xFF, (timestamp >> 8) & 0xFF,
                    timestamp & 0xFF, (timestamp >> 24) & 0xFF, 0, 0, 0))
    return header + payload + struct.pack(">I", size + 11)


def flv_scene() -> bytes:
    header = b"FLV\x01\x05\x00\x00\x00\x09\x00\x00\x00\x00"
    sps = b"\x67\x42\xC0\x1E\xD9\x00\xA0\x47\xFE\x88"
    pps = b"\x68\xCE\x38\x80"
    avc_config = (b"\x17\x00\x00\x00\x00\x01\x42\xC0\x1E\xFF\xE1" +
                  struct.pack(">H", len(sps)) + sps + b"\x01" +
                  struct.pack(">H", len(pps)) + pps)
    avc_idr = b"\x17\x01\x00\x00\x00\x00\x00\x00\x06\x65\x88\x84\xAA\x22\x33"
    aac_config = b"\xAF\x00\x11\x90"
    return (header + flv_tag(18, 0, b"\x02\x00\x00\x00") +
            flv_tag(9, 0, avc_config) + flv_tag(8, 0, aac_config) +
            flv_tag(9, 0, avc_idr))


def chunk(data: bytes) -> bytes:
    return f"{len(data):X}\r\n".encode("ascii") + data + b"\r\n"


class TlsOrigin:
    def __init__(self, cert: Path, key: Path) -> None:
        self.cert = cert
        self.key = key
        self.listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.listener.bind((HOST, 0))
        self.listener.listen(1)
        self.port = self.listener.getsockname()[1]
        self.request = b""
        self.error: BaseException | None = None
        self.done = threading.Event()
        self.thread = threading.Thread(target=self._serve, daemon=True)

    def start(self) -> None:
        self.thread.start()

    def close(self) -> None:
        try:
            self.listener.close()
        except OSError:
            pass
        self.thread.join(timeout=3)

    def _serve(self) -> None:
        try:
            context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            context.load_cert_chain(str(self.cert), str(self.key))
            raw, _ = self.listener.accept()
            with context.wrap_socket(raw, server_side=True) as conn:
                conn.settimeout(5)
                while b"\r\n\r\n" not in self.request:
                    block = conn.recv(4096)
                    if not block:
                        return
                    self.request += block
                wire = b"HTTP/1.1 200 OK\r\nContent-Type: video/x-flv\r\n" \
                       b"Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
                wire += chunk(flv_scene()) + b"0\r\n\r\n"
                conn.sendall(wire)
        except BaseException as error:
            self.error = error
        finally:
            self.done.set()


class PlainOrigin:
    def __init__(self) -> None:
        self.listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.listener.bind((HOST, 0))
        self.listener.listen(1)
        self.port = self.listener.getsockname()[1]
        self.request = b""
        self.error: BaseException | None = None
        self.done = threading.Event()
        self.thread = threading.Thread(target=self._serve, daemon=True)

    def start(self) -> None:
        self.thread.start()

    def close(self) -> None:
        try:
            self.listener.close()
        except OSError:
            pass
        self.thread.join(timeout=3)

    def _serve(self) -> None:
        try:
            conn, _ = self.listener.accept()
            with conn:
                conn.settimeout(5)
                while True:
                    block = conn.recv(4096)
                    if not block:
                        break
                    self.request += block
        except BaseException as error:
            self.error = error
        finally:
            self.done.set()


def read_ready(process: subprocess.Popen[bytes]) -> int:
    with selectors.DefaultSelector() as selector:
        selector.register(process.stdout, selectors.EVENT_READ)
        if not selector.select(timeout=5):
            raise AssertionError("Edge did not print READY")
    line = process.stdout.readline()
    match = re.fullmatch(rb"READY http://127\.0\.0\.1:(\d+)\n", line)
    if not match:
        raise AssertionError(f"unexpected READY line {line!r}")
    return int(match[1])


def socket_count(pid: int) -> int:
    count = 0
    for fd in Path(f"/proc/{pid}/fd").iterdir():
        try:
            count += os.readlink(fd).startswith("socket:[")
        except FileNotFoundError:
            continue  # A worker closed this socket while we were sampling.
    return count


def run_edge(origin: TlsOrigin | PlainOrigin, ca_file: Path, server_name: str,
             allow_origin_error: bool = False) -> tuple[bytes, bytes, bytes]:
    origin.start()
    process = subprocess.Popen(
        [SERVER, "--role", "edge", "--origin", f"{HOST}:{origin.port}",
         "--origin-relay-token", "relay-secret", "--origin-tls",
         "--origin-ca", str(ca_file), "--origin-server-name", server_name,
         "--http-port", "0"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, bufsize=0)
    try:
        http_port = read_ready(process)
        baseline = socket_count(process.pid)
        with socket.create_connection((HOST, http_port), timeout=5) as viewer:
            viewer.settimeout(8)
            viewer.sendall(
                (f"GET /live/demo.flv HTTP/1.1\r\nHost: 127.0.0.1:{http_port}\r\n"
                 "Connection: close\r\n\r\n").encode("ascii"))
            response_parts = []
            while True:
                block = viewer.recv(65536)
                if not block:
                    break
                response_parts.append(block)
            response = b"".join(response_parts)
        if not origin.done.wait(timeout=6):
            raise AssertionError("upstream did not finish")
        if origin.error is not None and not allow_origin_error:
            raise origin.error
        deadline = time.monotonic() + 2
        while socket_count(process.pid) != baseline and time.monotonic() < deadline:
            time.sleep(0.02)
        remaining = socket_count(process.pid)
        if remaining != baseline:
            raise AssertionError(f"Edge sockets after TLS close: {remaining}, expected {baseline}")
    finally:
        if process.poll() is None:
            process.send_signal(signal.SIGTERM)
        edge_output, edge_error = process.communicate(timeout=5)
        origin.close()
    if process.returncode != 0:
        raise AssertionError(f"Edge exited with status {process.returncode}")
    return response, origin.request, edge_output + edge_error


def main() -> int:
    with temporary_test_certificates() as certs:
        origin = TlsOrigin(certs.server_cert, certs.server_key)
        response, request, edge_error = run_edge(origin, certs.ca_cert, "origin.test")
        if b"relay-secret" in edge_error:
            raise AssertionError("relay token leaked in Edge logs")
        if b"HTTP/1.1 200 OK" not in response or b"\x17\x01" not in response:
            raise AssertionError(f"missing FLV response {response[:256]!r}")
        if b"GET /live/demo.flv HTTP/1.1" not in request:
            raise AssertionError("missing upstream request")
        if b"X-Relay-Token: relay-secret\r\n" not in request:
            raise AssertionError("missing relay token header")

        wrong = TlsOrigin(certs.wrong_san_cert, certs.wrong_san_key)
        response, request, edge_error = run_edge(wrong, certs.ca_cert, "origin.test", allow_origin_error=True)
        if b"relay-secret" in edge_error:
            raise AssertionError("relay token leaked in certificate failure logs")
        if (b"503 Service Unavailable" not in response and
                b"504 Gateway Timeout" not in response):
            raise AssertionError(f"certificate failure did not return 503/504 {response[:256]!r}")
        if request:
            raise AssertionError("certificate failure sent HTTP request")

        plain = PlainOrigin()
        response, request, edge_error = run_edge(plain, certs.ca_cert, "origin.test", allow_origin_error=True)
        if b"relay-secret" in edge_error:
            raise AssertionError("relay token leaked in plaintext failure logs")
        if (b"503 Service Unavailable" not in response and
                b"504 Gateway Timeout" not in response):
            raise AssertionError(f"TLS/plaintext mismatch did not return 503/504 {response[:256]!r}")
        if b"GET " in request or b"relay-secret" in request:
            raise AssertionError("TLS failure downgraded to plaintext HTTP")
        return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except Exception as error:
        print(f"FAIL: {error}", file=sys.stderr)
        raise
