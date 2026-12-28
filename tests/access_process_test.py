"""StreamRelay black-box media access control process tests."""
import contextlib
import json
import os
import re
import selectors
import signal
import socket
import struct
import subprocess
import sys
import time
import unittest
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path

SERVER = sys.argv.pop(1)
HOST = "127.0.0.1"
SECRET = "ctl-secret-value"
TOKENS = (
    "pub-valid-token-9f8a7b6c5d4e3f2a1b0c9d8e7f6a5b4c",
    "pub-new-token-0a1b2c3d4e5f60718293a4b5c6d7e8f9",
    "watch-t1-token-1a2b3c4d5e6f708192a3b4c5d6e7f809",
    "watch-t2-token-2b3c4d5e6f708192a3b4c5d6e7f8091a",
    "watch-short-token-3c4d5e6f708192a3b4c5d6e7f8091a2b",
    "wrong-purpose-token-4d5e6f708192a3b4c5d6e7f8091a2b3c",
    "wrong-key-token-5e6f708192a3b4c5d6e7f8091a2b3c4d",
    "forged-token-6f708192a3b4c5d6e7f8091a2b3c4d5e",
)
EXTRA_TOKENS = (
    "revoked-matrix-token-7a7a7a7a7a7a7a7a7a7a7a7a7a7a7a7a",
    "expired-matrix-token-8b8b8b8b8b8b8b8b8b8b8b8b8b8b8b8b",
    "watch-t3-token-3d3d3d3d3d3d3d3d3d3d3d3d3d3d3d3d3d",
    "watch-hls-token-4e4e4e4e4e4e4e4e4e4e4e4e4e4e4e4e4e",
    "pub-short-token-5f5f5f5f5f5f5f5f5f5f5f5f5f5f5f5f5f",
    "watch-hls-exp-token-6a6a6a6a6a6a6a6a6a6a6a6a6a6a6a6a",
)
ALL_SECRETS = TOKENS + EXTRA_TOKENS + (SECRET, "never-registered-token")


@contextlib.contextmanager
def child(*argv, **options):
    with subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          bufsize=0, **options) as process:
        try:
            yield process
        finally:
            if process.poll() is None:
                process.kill()
            process.wait(timeout=5)


def ready(process, rtc=False):
    with selectors.DefaultSelector() as events:
        events.register(process.stdout, selectors.EVENT_READ)
        if not events.select(timeout=5):
            raise TimeoutError("no startup result")
    line = process.stdout.readline()
    pattern = (rb"READY rtmp://" + HOST.replace(".", r"\.").encode() + rb":(\d+) "
               + b"http" + rb"://" + HOST.replace(".", r"\.").encode() + rb":(\d+)")
    if rtc:
        pattern += rb" rtc\.udp://127\.0\.0\.1:([1-9]\d*)"
    match = re.fullmatch(pattern + rb"\n", line)
    if not match or int(match[1]) == 0 or int(match[2]) == 0:
        raise AssertionError(f"unexpected startup line {line!r}")
    return (HOST, int(match[1])), (HOST, int(match[2]))


def recv_exact(sock, size):
    data = bytearray()
    deadline = time.monotonic() + 3
    while len(data) < size:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError(f"incomplete read {len(data)}/{size}")
        sock.settimeout(min(0.5, remaining))
        try:
            block = sock.recv(size - len(data))
        except socket.timeout:
            continue
        except InterruptedError:
            continue
        if not block:
            raise EOFError(f"eof at {len(data)}/{size}")
        data.extend(block)
    return bytes(data)


def expect_event(proc, event):
    with selectors.DefaultSelector() as selector:
        selector.register(proc.stderr, selectors.EVENT_READ)
        deadline = time.monotonic() + 5
        data = bytearray()
        while event not in data:
            remaining = deadline - time.monotonic()
            if remaining <= 0 or not selector.select(remaining):
                raise AssertionError(f"missing {event!r} in {bytes(data)!r}")
            block = os.read(proc.stderr.fileno(), 4096)
            if not block:
                raise AssertionError(f"eof before {event!r} in {bytes(data)!r}")
            data.extend(block)


def amf0_str(text):
    raw = text.encode("utf-8")
    return b"\x02" + struct.pack(">H", len(raw)) + raw


def amf0_num(val):
    return b"\x00" + struct.pack(">d", float(val))


def amf0_null():
    return b"\x05"


def amf0_obj(pairs):
    out = bytearray(b"\x03")
    for k, v in pairs:
        kb = k.encode("utf-8")
        out += struct.pack(">H", len(kb)) + kb + v
    out += b"\x00\x00\x09"
    return bytes(out)


def rtmp_chunk(csid, msg_type, stream_id, payload, ts=0, chunk_size=128):
    out = bytearray()
    first_ts = ts if ts < 0xFFFFFF else 0xFFFFFF
    out.append(csid & 0x3F)
    out += first_ts.to_bytes(3, "big")
    out += len(payload).to_bytes(3, "big")
    out.append(msg_type)
    out += stream_id.to_bytes(4, "little")
    if ts >= 0xFFFFFF:
        out += ts.to_bytes(4, "big")
    for offset in range(0, len(payload), chunk_size):
        if offset > 0:
            out.append(0xC0 | (csid & 0x3F))
            if ts >= 0xFFFFFF:
                out += ts.to_bytes(4, "big")
        out += payload[offset:offset + chunk_size]
    return bytes(out)


def rtmp_handshake(sock):
    c1 = bytes((i % 251 for i in range(1536)))
    sock.sendall(b"\x03" + c1)
    s0s1s2 = recv_exact(sock, 1 + 1536 + 1536)
    if s0s1s2[0] != 3 or s0s1s2[1 + 1536:] != c1:
        raise AssertionError("invalid S0/S1/S2")
    sock.sendall(s0s1s2[1:1 + 1536])


def rtmp_open_stream(sock, app):
    rtmp_handshake(sock)
    tc_url = f"rtmp://{HOST}:{sock.getpeername()[1]}/{app}"
    connect_body = (
        amf0_str("connect")
        + amf0_num(1)
        + amf0_obj([("app", amf0_str(app)), ("tcUrl", amf0_str(tc_url))])
    )
    sock.sendall(rtmp_chunk(3, 20, 0, connect_body))
    deadline = time.monotonic() + 3
    buf = bytearray()
    while time.monotonic() < deadline and b"NetConnection.Connect.Success" not in buf:
        sock.settimeout(max(0.05, deadline - time.monotonic()))
        try:
            block = sock.recv(4096)
        except socket.timeout:
            continue
        if not block:
            raise AssertionError(f"eof waiting Connect.Success: {bytes(buf)!r}")
        buf.extend(block)
    if b"NetConnection.Connect.Success" not in buf:
        raise AssertionError(f"missing Connect.Success in {bytes(buf)!r}")
    cs_body = amf0_str("createStream") + amf0_num(2) + amf0_null()
    sock.sendall(rtmp_chunk(3, 20, 0, cs_body))
    deadline = time.monotonic() + 3
    buf = bytearray()
    while time.monotonic() < deadline and b"_result" not in buf:
        sock.settimeout(max(0.05, deadline - time.monotonic()))
        try:
            block = sock.recv(4096)
        except socket.timeout:
            continue
        if not block:
            raise AssertionError(f"eof waiting createStream _result: {bytes(buf)!r}")
        buf.extend(block)
    if b"_result" not in buf:
        raise AssertionError(f"missing createStream _result in {bytes(buf)!r}")


def rtmp_send_publish(sock, stream):
    pub_body = (
        amf0_str("publish")
        + amf0_num(3)
        + amf0_null()
        + amf0_str(stream)
        + amf0_str("live")
    )
    sock.sendall(rtmp_chunk(8, 20, 1, pub_body))
    sock.settimeout(2)
    deadline = time.monotonic() + 2
    out = bytearray()
    while time.monotonic() < deadline:
        sock.settimeout(max(0.05, deadline - time.monotonic()))
        try:
            block = sock.recv(4096)
        except socket.timeout:
            if out:
                break
            raise
        if not block:
            break
        out.extend(block)
        if b"NetStream.Publish.Start" in out or b"NetStream.Publish.Unauthorized" in out or b"NetStream.Publish.BadName" in out:
            break
    return bytes(out)


def make_avc_seq_header():
    sps = b"\x67\x64\x00\x1f"
    pps = b"\x68\xeb\xe3"
    return (
        b"\x17\x00\x00\x00\x00\x01\x64\x00\x1f\xff\xe1"
        + struct.pack(">H", len(sps)) + sps
        + b"\x01" + struct.pack(">H", len(pps)) + pps
    )


def make_avc_idr(fill_size=128):
    nalu = b"\x65" + b"\x42" * fill_size
    return b"\x17\x01\x00\x00\x00" + struct.pack(">I", len(nalu)) + nalu


def make_avc_pframe(fill_size=384):
    nalu = b"\x41" + b"\x55" * fill_size
    return b"\x27\x01\x00\x00\x00" + struct.pack(">I", len(nalu)) + nalu


def make_aac_seq_header():
    return b"\xaf\x00\x11\x90"


def http_get(addr, path, timeout=2):
    req = urllib.request.Request(
        f"http://{addr[0]}:{addr[1]}{path}",
        headers={"Host": f"{addr[0]}:{addr[1]}", "Connection": "close"})
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    try:
        with opener.open(req, timeout=timeout) as resp:
            return resp.status, resp.read()
    except urllib.error.HTTPError as exc:
        return exc.code, exc.read()
    finally:
        opener.close()


def raw_http_get(addr, path, timeout=2, rcvbuf=None):
    if rcvbuf is None:
        sock = socket.create_connection(addr, timeout)
    else:
        sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, rcvbuf)
        sock.settimeout(timeout)
        sock.connect(addr)
    try:
        req = (f"GET {path} HTTP/1.1\r\nHost: {addr[0]}:{addr[1]}\r\n"
               "Connection: close\r\n\r\n")
        sock.sendall(req.encode("ascii"))
    except Exception:
        sock.close()
        raise
    return sock


def http_status_and_eof(sock, timeout=3):
    """Assert an unauthorized HTTP response is 403 and the server closes the connection."""
    deadline = time.monotonic() + timeout
    data = bytearray()
    while True:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise AssertionError(f"HTTP connection not closed after rejection: {bytes(data)[:200]!r}")
        sock.settimeout(min(0.2, remaining))
        try:
            block = sock.recv(65536)
        except socket.timeout:
            continue
        except InterruptedError:
            continue
        if not block:
            break
        data.extend(block)
    header = bytes(data.split(b"\r\n\r\n", 1)[0])
    if not header.startswith(b"HTTP/1.1 403 "):
        raise AssertionError(f"expected 403 Forbidden, got {bytes(data)[:200]!r}")


def control(control_addr, method, path, body=None, token=SECRET):
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    data = None
    headers = {"X-Control-Token": token}
    if body is not None:
        data = urllib.parse.urlencode(body).encode("ascii")
        headers["Content-Type"] = "application/x-www-form-urlencoded"
    req = urllib.request.Request(
        f"http://{control_addr[0]}:{control_addr[1]}{path}",
        data=data, headers=headers, method=method)
    try:
        with opener.open(req, timeout=2) as resp:
            return resp.status, json.loads(resp.read().decode("utf-8"))
    except urllib.error.HTTPError as exc:
        return exc.code, exc.read().decode("utf-8", "replace")
    finally:
        opener.close()


def register(control_addr, token, stream_key, purpose, ttl_ms=60000):
    return control(control_addr, "POST", "/control/v1/grants", {
        "token": token,
        "stream_key": stream_key,
        "purpose": purpose,
        "expires_at_ms": int(time.time() * 1000) + ttl_ms,
    })


def revoke(control_addr, token):
    return control(control_addr, "POST", "/control/v1/grants/revoke", {"token": token})


def stream_state(control_addr, stream_key):
    return control(control_addr, "GET",
                   "/control/v1/streams?stream_key=" + urllib.parse.quote(stream_key, safe=""))


def wait_for_state(control_addr, stream_key, field, expected, timeout=3):
    deadline = time.monotonic() + timeout
    last = None
    while time.monotonic() < deadline:
        status, last = stream_state(control_addr, stream_key)
        if status == 200 and last.get(field) == expected:
            return last
        time.sleep(0.02)
    raise AssertionError(f"timeout waiting {field}={expected}: {last}")


def send_key_ready_frames(pub):
    pub.sendall(rtmp_chunk(6, 9, 1, make_avc_seq_header(), ts=0))
    pub.sendall(rtmp_chunk(4, 8, 1, make_aac_seq_header(), ts=0))
    pub.sendall(rtmp_chunk(6, 9, 1, make_avc_idr(128), ts=40))
    # Seal a first HLS segment by starting a new GOP >= 2000 ms later.
    pub.sendall(rtmp_chunk(6, 9, 1, make_avc_idr(128), ts=2100))
    pub.sendall(rtmp_chunk(4, 8, 1, make_aac_seq_header(), ts=2100))


def read_until(sock, needle, timeout=3):
    data = bytearray()
    deadline = time.monotonic() + timeout
    while needle not in data:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError(f"missing {needle!r} in {bytes(data)[:256]!r}")
        sock.settimeout(min(0.1, remaining))
        try:
            block = sock.recv(65536)
        except socket.timeout:
            continue
        except InterruptedError:
            continue
        if not block:
            raise EOFError(f"eof before {needle!r} in {bytes(data)[:256]!r}")
        data.extend(block)
    return bytes(data)


def expect_eof(sock, timeout=3):
    deadline = time.monotonic() + timeout
    while True:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise AssertionError("expected eof, connection still open")
        sock.settimeout(min(0.1, remaining))
        try:
            data = sock.recv(65536)
        except socket.timeout:
            continue
        except InterruptedError:
            continue
        if not data:
            return


def read_http_headers_only(sock, timeout=3):
    """Read and return HTTP response headers only, leaving body bytes unread in the kernel socket."""
    data = bytearray()
    deadline = time.monotonic() + timeout
    while not data.endswith(b"\r\n\r\n"):
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError(f"incomplete HTTP headers: {bytes(data)!r}")
        sock.settimeout(min(0.5, remaining))
        try:
            b = sock.recv(1)
        except socket.timeout:
            continue
        if not b:
            raise EOFError(f"eof inside HTTP headers: {bytes(data)!r}")
        data.extend(b)
    return bytes(data)


def drain_socket_until_closed(sock, timeout=3):
    """Drain remaining bytes from `sock` until EOF or reset. Returns (body_bytes, outcome, elapsed_s)."""
    start = time.monotonic()
    deadline = start + timeout
    total = 0
    sock.settimeout(0.2)
    while True:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            return total, "timeout_still_open", time.monotonic() - start
        sock.settimeout(min(0.2, remaining))
        try:
            block = sock.recv(65536)
        except socket.timeout:
            continue
        except InterruptedError:
            continue
        except ConnectionResetError:
            return total, "reset", time.monotonic() - start
        except OSError:
            return total, "os_error", time.monotonic() - start
        if not block:
            return total, "eof", time.monotonic() - start
        total += len(block)


def make_unique_avc_pframe(seq, fill_size=384):
    """Deterministic, uniquely identifiable AVCC P-frame payload for byte-exact frame checks."""
    prefix = bytes([0x41]) + struct.pack(">I", seq) + bytes([(seq * 7) & 0xFF])
    nalu = prefix + bytes([(0x50 + (seq % 40)) & 0xFF]) * max(16, fill_size - len(prefix))
    return b"\x27\x01\x00\x00\x00" + struct.pack(">I", len(nalu)) + nalu


def load_fixture_flv_tags():
    """Load tests/fixtures/hls_scene_a_sample.flv and return list of (type_id, ts_ms, rtmp_payload).

    This fixture is a bounded 3-GOP excerpt (79 KB) of M1.5 Scene M15-A from
    test-results/m15/20261222-run1/smoke_obs4.flv (red '#FF0000' + white 'A' test card +
    440 Hz sine tone synthesized by tools/m15_assets.py; see fixture-provenance.json).
    """
    path = Path(__file__).resolve().parent / "fixtures" / "hls_scene_a_sample.flv"
    raw = path.read_bytes()
    if raw[:9] != b"FLV\x01\x05\x00\x00\x00\x09":
        raise AssertionError("fixture FLV header mismatch")
    pos = 13
    tags = []
    while pos + 15 <= len(raw):
        ttype = raw[pos]
        size = int.from_bytes(raw[pos + 1:pos + 4], "big")
        ts = int.from_bytes(raw[pos + 4:pos + 7], "big") | (raw[pos + 7] << 24)
        end = pos + 11 + size + 4
        if end > len(raw):
            raise AssertionError("truncated fixture tag")
        tags.append((ttype, ts, raw[pos + 11:pos + 11 + size]))
        pos = end
    if pos != len(raw) or not tags:
        raise AssertionError("fixture tag boundary mismatch")
    return tags


class FlvChunkedReader:
    """Incrementally decode an HTTP/1.1 chunked HTTP-FLV stream into complete FLV video tags.

    Incomplete HTTP chunk or FLV tag bytes stay buffered across reads; malformed chunk
    sizes, missing chunk CRLFs, or PreviousTagSize mismatches raise AssertionError.
    """

    def __init__(self, sock):
        self.sock = sock
        self.http_buf = bytearray()
        self.flv_buf = bytearray()
        self.headers_checked = False
        self.flv_header_checked = False
        self.done = False
        self.tag_count = 0
        self.video_tags = []  # list of (timestamp_ms, payload_bytes)

    def feed(self, block):
        if block == b"":
            self.done = True
            return
        self.http_buf.extend(block)
        self._drain_http()

    def _drain_http(self):
        if not self.headers_checked:
            sep = self.http_buf.find(b"\r\n\r\n")
            if sep < 0:
                return
            head = bytes(self.http_buf[:sep])
            if not head.startswith(b"HTTP/1.1 200"):
                raise AssertionError(f"expected HTTP 200 FLV stream, got {head[:120]!r}")
            if b"Transfer-Encoding: chunked" not in head:
                raise AssertionError(f"missing chunked encoding in {head!r}")
            del self.http_buf[:sep + 4]
            self.headers_checked = True

        buf = self.http_buf
        pos = 0
        while pos < len(buf):
            nl = buf.find(b"\r\n", pos)
            if nl < 0:
                break
            try:
                chunk_len = int(bytes(buf[pos:nl]).split(b";", 1)[0].strip(), 16)
            except ValueError as exc:
                raise AssertionError(f"invalid chunk size {bytes(buf[pos:nl])!r}") from exc
            if chunk_len == 0:
                if nl + 4 <= len(buf) and buf[nl + 2:nl + 4] == b"\r\n":
                    pos = nl + 4
                    self.done = True
                    break
                trailer_end = buf.find(b"\r\n\r\n", nl + 2)
                if trailer_end < 0:
                    break
                pos = trailer_end + 4
                self.done = True
                break
            chunk_end = nl + 2 + chunk_len
            if chunk_end + 2 > len(buf):
                break
            if buf[chunk_end:chunk_end + 2] != b"\r\n":
                raise AssertionError("missing CRLF after HTTP chunk payload")
            self.flv_buf.extend(buf[nl + 2:chunk_end])
            pos = chunk_end + 2
        if pos:
            del buf[:pos]
        self._drain_flv_tags()

    def _drain_flv_tags(self):
        buf = self.flv_buf
        pos = 0
        if not self.flv_header_checked:
            if len(buf) < 13:
                return
            if bytes(buf[:9]) != b"FLV\x01\x05\x00\x00\x00\x09":
                raise AssertionError(f"unexpected FLV header {bytes(buf[:9])!r}")
            pos = 13
            self.flv_header_checked = True
        while pos + 15 <= len(buf):
            size = int.from_bytes(buf[pos + 1:pos + 4], "big")
            end = pos + 11 + size + 4
            if end > len(buf):
                break
            prev_size = int.from_bytes(buf[pos + 11 + size:end], "big")
            if prev_size != 11 + size:
                raise AssertionError(f"PreviousTagSize {prev_size} != {11 + size}")
            ttype = buf[pos]
            ts_ms = (buf[pos + 7] << 24) | int.from_bytes(buf[pos + 4:pos + 7], "big")
            if ttype == 9:
                self.video_tags.append((ts_ms, bytes(buf[pos + 11:pos + 11 + size])))
            self.tag_count += 1
            pos = end
        if pos:
            del buf[:pos]

    def expect_video(self, expected, since=0, timeout=3):
        """Compare the actual live sequence, including its first frame, without timing sleeps."""
        deadline = time.monotonic() + timeout
        while not self.done:
            actual = [(ts, data) for ts, data in self.video_tags if ts >= since]
            if len(actual) >= len(expected):
                break
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                break
            self.sock.settimeout(remaining)
            try:
                self.feed(self.sock.recv(65536))
            except socket.timeout:
                break
        actual = [(ts, data) for ts, data in self.video_tags if ts >= since]
        if actual != expected:
            raise AssertionError(f"video sequence mismatch: {len(actual)}/{len(expected)} frames, "
                                 f"timestamps: {[ts for ts, _ in actual]}")


class AccessProcess(unittest.TestCase):
    def setUp(self):
        self._saved_env_token = os.environ.pop("STREAMRELAY_CONTROL_TOKEN", None)

    def tearDown(self):
        if self._saved_env_token is not None:
            os.environ["STREAMRELAY_CONTROL_TOKEN"] = self._saved_env_token

    def start_server(self, control_port, rtc=False):
        proc = subprocess.Popen(
            [SERVER, "--rtmp", "--port", "0", "--http-port", "0", "--workers", "2",
             "--control-port", str(control_port), "--control-token", SECRET] + (["--rtc-port", "0"] if rtc else []),
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, bufsize=0)
        self.addCleanup(self.stop_server, proc)
        rtmp_addr, http_addr = ready(proc, rtc)
        control_addr = (HOST, control_port)
        for _ in range(50):
            try:
                status, _ = control(control_addr, "GET", "/control/v1/streams?stream_key=x",
                                    token="probe")
                if status == 403:
                    break
            except Exception:
                time.sleep(0.02)
        else:
            raise AssertionError("control endpoint never became ready")
        return proc, rtmp_addr, http_addr, control_addr

    @staticmethod
    def stop_server(proc):
        if proc.poll() is None:
            proc.send_signal(signal.SIGKILL)
            proc.wait(timeout=4)
        for pipe in (proc.stdout, proc.stderr):
            if pipe is not None and not pipe.closed:
                pipe.close()

    def finish_server(self, proc, extra_forbidden=()):
        if proc.poll() is None:
            proc.send_signal(signal.SIGTERM)
        out, err = proc.communicate(timeout=6)
        self.assertEqual(proc.returncode, 0, err)
        for secret in tuple(ALL_SECRETS) + tuple(extra_forbidden):
            self.assertNotIn(secret.encode(), out, f"secret leaked in stdout: {secret!r}")
            self.assertNotIn(secret.encode(), err, f"secret leaked in stderr: {secret!r}")
        return out, err

    def free_port(self):
        with socket.socket() as sock:
            sock.bind((HOST, 0))
            return sock.getsockname()[1]

    def test_ac07_ac01_startup_config_and_unauthorized_requests(self):
        for args in (
            ["--rtmp", "--control-port", str(self.free_port())],
            ["--rtmp", "--control-token", SECRET],
        ):
            with child(SERVER, *args) as proc:
                out, err = proc.communicate(timeout=5)
                self.assertGreater(proc.returncode, 0)
                self.assertIn(b"START_FAILED", err)
                self.assertNotIn(SECRET.encode(), err)
        with socket.socket() as occupied:
            occupied.bind((HOST, 0))
            occupied.listen()
            port = occupied.getsockname()[1]
            with child(SERVER, "--rtmp", "--port", "0", "--http-port", "0",
                       "--control-port", str(port), "--control-token", SECRET) as proc:
                out, err = proc.communicate(timeout=5)
                self.assertGreater(proc.returncode, 0)
                self.assertIn(b"START_FAILED", err)
                self.assertIn(b"control port bind failed", err)
                self.assertNotIn(SECRET.encode(), err)

        proc, rtmp_addr, http_addr, control_addr = self.start_server(self.free_port())
        key = "__defaultVhost__/live/guard"
        pub, watch, wrong_purpose, wrong_key, _, _, _, forged = TOKENS
        self.assertEqual(register(control_addr, pub, key, "publish")[0], 200)
        self.assertEqual(register(control_addr, watch, key, "watch")[0], 200)
        self.assertEqual(register(control_addr, wrong_purpose, key, "publish")[0], 200)
        self.assertEqual(register(control_addr, wrong_key, "__defaultVhost__/live/other", "watch")[0], 200)

        self.assertEqual(control(control_addr, "POST", "/control/v1/grants",
                                 {"token": "x"}, token="wrong")[0], 403)
        self.assertEqual(control(control_addr, "POST", "/control/v1/grants",
                                 {"token": "x"}, token="")[0], 403)
        self.assertEqual(control(control_addr, "POST", "/control/v1/grants",
                                 {"token": "x"})[0], 400)
        self.assertEqual(control(control_addr, "PUT", "/control/v1/grants",
                                 {"token": "x"})[0], 405)
        self.assertEqual(control(control_addr, "GET", "/control/v1/unknown")[0], 404)

        for stream_name in ("guard", "guard?token=" + forged,
                            "guard?token=" + watch, "guard?token=" + wrong_key):
            with socket.create_connection(rtmp_addr, 2) as sock:
                rtmp_open_stream(sock, "live")
                reply = rtmp_send_publish(sock, stream_name)
                self.assertIn(b"NetStream.Publish.Unauthorized", reply)
        self.assertEqual(stream_state(control_addr, key)[1]["publishing"], False)

        for path in (
            "/live/guard.flv",
            "/live/guard.flv?token=" + forged,
            "/live/guard.flv?token=" + wrong_purpose,
            "/live/guard.flv?token=" + wrong_key,
            "/live/guard/index.m3u8",
            "/live/guard/index.m3u8?token=" + wrong_purpose,
            "/live/guard/1.ts?token=" + forged,
        ):
            with raw_http_get(http_addr, path) as sock:
                self.assertIn(b"403 Forbidden", read_until(sock, b"\r\n\r\n"), path)
        self.assertEqual(stream_state(control_addr, key)[1]["subscribers"], 0)
        proc.send_signal(signal.SIGTERM)
        out, err = proc.communicate(timeout=5)
        self.assertEqual(proc.returncode, 0, err)
        for token in TOKENS:
            self.assertNotIn(token.encode(), out + err)
        self.assertNotIn(SECRET.encode(), out + err)

    def test_shutdown_with_rtc_worker_ac7(self):
        for sig in (signal.SIGINT, signal.SIGTERM):
            with self.subTest(signal=sig):
                proc, *_ = self.start_server(self.free_port(), rtc=True)
                proc.send_signal(sig)
                self.assertEqual(proc.wait(timeout=6), 0)
                self.finish_server(proc)

    def test_scoped_stream_release_ac7(self):
        proc, rtmp_addr, http_addr, addr = self.start_server(self.free_port(), rtc=True)
        key = "__defaultVhost__/live/stage"
        pub, pub_new, viewer, future = TOKENS[:4]
        body = {"token": pub, "stream_key": key, "purpose": "publish",
                "scope": "trial.1", "expires_at_ms": int(time.time() * 1000) + 60000}
        self.assertEqual(control(addr, "POST", "/control/v1/grants", body)[0], 200)
        self.assertEqual(register(addr, viewer, key, "watch")[0], 200)

        def attach(token):
            sock = socket.create_connection(rtmp_addr, 2)
            self.addCleanup(sock.close)
            rtmp_open_stream(sock, "live")
            reply = rtmp_send_publish(sock, "stage?token=" + token)
            self.assertIn(b"NetStream.Publish.Start", reply)
            send_key_ready_frames(sock)
            wait_for_state(addr, key, "ready", True)

        playlist = "/live/stage.m3u8?token="
        segment = "/live/stage/1.ts?token="
        attach(pub)
        self.assertEqual(http_get(http_addr, segment + viewer)[0], 200)
        self.assertEqual(revoke(addr, pub)[0], 200)
        wait_for_state(addr, key, "publishing", False)
        # A still valid viewer can finish reading the stopped publication.
        time.sleep(0.6)
        self.assertEqual(http_get(http_addr, segment + viewer)[0], 200)
        self.assertEqual(revoke(addr, viewer)[0], 200)
        time.sleep(0.6)
        self.assertEqual(register(addr, future, key, "watch")[0], 200)
        self.assertEqual(http_get(http_addr, segment + future)[0], 404)
        self.assertEqual(http_get(http_addr, playlist + future)[0], 404)
        self.assertEqual(register(addr, pub_new, key, "publish")[0], 200)
        attach(pub_new)
        status, data = http_get(http_addr, playlist + future)
        self.assertEqual(status, 200)
        self.assertTrue(b"#EXT-X-DISCONTINUITY" in data)
        self.assertEqual(http_get(http_addr, segment + future)[0], 404)
        self.finish_server(proc)

    def test_ac02_ac03_ac04_ac05_ac06_ac09_full_lifecycle(self):
        proc, rtmp_addr, http_addr, control_addr = self.start_server(self.free_port())
        key = "__defaultVhost__/live/stage"
        pub, pub_new, t1, t2, short, wrong_purpose, wrong_key, forged = TOKENS
        self.assertEqual(register(control_addr, pub, key, "publish")[0], 200)
        self.assertEqual(register(control_addr, pub_new, key, "publish")[0], 200)
        self.assertEqual(register(control_addr, t1, key, "watch")[0], 200)
        self.assertEqual(register(control_addr, t2, key, "watch")[0], 200)
        self.assertEqual(register(control_addr, short, key, "watch", ttl_ms=2200)[0], 200)
        self.assertEqual(register(control_addr, wrong_purpose, key, "publish")[0], 200)
        self.assertEqual(register(control_addr, wrong_key, "__defaultVhost__/live/other", "watch")[0], 200)
        self.assertEqual(register(control_addr, pub, key, "publish")[0], 200)
        self.assertEqual(revoke(control_addr, "never-registered-token")[1]["closed"], 0)

        pub_sock = socket.create_connection(rtmp_addr, 2)
        self.addCleanup(pub_sock.close)
        rtmp_open_stream(pub_sock, "live")
        reply = rtmp_send_publish(pub_sock, "stage?token=" + pub)
        self.assertIn(b"NetStream.Publish.Start", reply)
        state = wait_for_state(control_addr, key, "publishing", True)
        self.assertFalse(state["ready"])
        generation = state["generation"]
        self.assertGreater(generation, 0)

        send_key_ready_frames(pub_sock)
        state = wait_for_state(control_addr, key, "ready", True)
        self.assertEqual(state["generation"], generation)
        self.assertTrue(state["publishing"])

        with socket.create_connection(http_addr, 2) as flv1:
            flv1.sendall(f"GET /live/stage.flv?token={t1} HTTP/1.1\r\n"
                         f"Host: {HOST}:{http_addr[1]}\r\nConnection: close\r\n\r\n".encode("ascii"))
            self.assertIn(b"200 OK", read_until(flv1, b"FLV"))
            for i in range(1, 6):
                pub_sock.sendall(rtmp_chunk(6, 9, 1, make_avc_pframe(), ts=2100 + i * 33))
                time.sleep(0.01)
            self.assertEqual(wait_for_state(control_addr, key, "subscribers", 1)["subscribers"], 1)

            with socket.create_connection(http_addr, 2) as flv2:
                flv2.sendall(f"GET /live/stage.flv?token={t2} HTTP/1.1\r\n"
                             f"Host: {HOST}:{http_addr[1]}\r\nConnection: close\r\n\r\n".encode("ascii"))
                self.assertIn(b"200 OK", read_until(flv2, b"FLV"))
                self.assertEqual(wait_for_state(control_addr, key, "subscribers", 2)["subscribers"], 2)

                with socket.create_connection(http_addr, 2) as flv_short:
                    flv_short.sendall(f"GET /live/stage.flv?token={short} HTTP/1.1\r\n"
                                      f"Host: {HOST}:{http_addr[1]}\r\nConnection: close\r\n\r\n".encode("ascii"))
                    self.assertIn(b"200 OK", read_until(flv_short, b"FLV"))
                    self.assertEqual(wait_for_state(control_addr, key, "subscribers", 3)["subscribers"], 3)

                    status, playlist = http_get(http_addr, f"/live/stage/index.m3u8?token={t1}")
                    self.assertEqual(status, 200)
                    text = playlist.decode("ascii")
                    self.assertIn(f"?token={t1}", text)
                    seg_line = [line for line in text.splitlines() if line.endswith(".ts?token=" + t1)]
                    self.assertTrue(seg_line)
                    seg_status, seg_body = http_get(http_addr, "/live/stage/" + seg_line[-1])
                    self.assertEqual(seg_status, 200)
                    self.assertTrue(seg_body.startswith(b"\x47"))
                    with raw_http_get(http_addr, f"/live/stage/index.m3u8?token={wrong_key}") as sock:
                        self.assertIn(b"403 Forbidden", read_until(sock, b"\r\n\r\n"))
                    with raw_http_get(http_addr, f"/live/stage/1.ts?token={forged}") as sock:
                        self.assertIn(b"403 Forbidden", read_until(sock, b"\r\n\r\n"))

                    self.assertEqual(revoke(control_addr, t1)[1]["closed"], 1)
                    expect_eof(flv1, timeout=4)
                    self.assertEqual(revoke(control_addr, t1)[1]["closed"], 0)
                    with raw_http_get(http_addr, f"/live/stage.flv?token={t1}") as sock:
                        self.assertIn(b"403 Forbidden", read_until(sock, b"\r\n\r\n"))
                    self.assertEqual(wait_for_state(control_addr, key, "subscribers", 2)["subscribers"], 2)

                    # Short-lived watch ticket expires while its connection is active.
                    deadline = time.monotonic() + 4
                    while time.monotonic() < deadline:
                        try:
                            expect_eof(flv_short, timeout=0.3)
                            break
                        except (AssertionError, TimeoutError):
                            continue
                    else:
                        self.fail("expired watch connection was not closed")
                    with raw_http_get(http_addr, f"/live/stage.flv?token={short}") as sock:
                        self.assertIn(b"403 Forbidden", read_until(sock, b"\r\n\r\n"))
                    self.assertEqual(wait_for_state(control_addr, key, "subscribers", 1)["subscribers"], 1)

                    self.assertEqual(revoke(control_addr, pub)[1]["closed"], 1)
                    wait_for_state(control_addr, key, "publishing", False)
                    expect_event(proc, b"RTMP_PUBLISH_STOP key=__defaultVhost__/live/stage")
                    expect_eof(pub_sock)
                    pub_sock.close()
                    read_until(flv2, b"0\r\n\r\n")
                    wait_for_state(control_addr, key, "subscribers", 0)

                    with socket.create_connection(rtmp_addr, 2) as old_pub:
                        rtmp_open_stream(old_pub, "live")
                        self.assertIn(b"NetStream.Publish.Unauthorized",
                                      rtmp_send_publish(old_pub, "stage?token=" + pub))
                    with socket.create_connection(rtmp_addr, 2) as new_pub:
                        rtmp_open_stream(new_pub, "live")
                        self.assertIn(b"NetStream.Publish.Start",
                                      rtmp_send_publish(new_pub, "stage?token=" + pub_new))
                        self.assertGreater(
                            wait_for_state(control_addr, key, "publishing", True)["generation"],
                            generation)
                        send_key_ready_frames(new_pub)
                        wait_for_state(control_addr, key, "ready", True)
        proc.send_signal(signal.SIGTERM)
        out, err = proc.communicate(timeout=5)
        self.assertEqual(proc.returncode, 0, err)
        for token in TOKENS:
            self.assertNotIn(token.encode(), out + err)
        self.assertNotIn(SECRET.encode(), out + err)

    def test_ac01_ticket_state_matrix_all_entrypoints_and_healthy_stream_continues(self):
        """AC-01: pure missing/forged/wrong-purpose/wrong-key/expired/revoked matrix.

        Entrypoints:
          - RTMP publish
          - HTTP-FLV (/live/<s>.flv)
          - HLS index playlist (/live/<s>/index.m3u8)
          - HLS named playlist (/live/<s>.m3u8)
          - HLS segment (/live/<s>/<seq>.ts) -- single canonical segment endpoint form

        Each negative kind is isolated:
          - missing: no ?token=
          - forged: never-registered token
          - wrong-purpose: publish token for THIS stream key used to watch; watch token for free_key
            used to publish (so key and expiry are valid; only purpose is wrong)
          - wrong-key: watch token for another key used to watch this key; publish token for another
            key used to publish this key
          - expired: token whose expires_at_ms has passed naturally (both watch and publish purpose)
          - revoked: token explicitly revoked via control API (both watch and publish purpose)
        Rejected publishes must not create a publisher on a free key or disturb the live stream;
        rejected plays must not add subscribers. The healthy stream continues to deliver media.
        """
        proc, rtmp_addr, http_addr, control_addr = self.start_server(self.free_port())
        key = "__defaultVhost__/live/matrix"
        other_key = "__defaultVhost__/live/otherstream"
        free_key = "__defaultVhost__/live/unclaimed"

        pub_live = TOKENS[0]
        forged = TOKENS[7]
        watch_wrong_key = EXTRA_TOKENS[0]
        watch_expired = EXTRA_TOKENS[1]
        watch_revoked = EXTRA_TOKENS[2]
        pub_wrong_key = EXTRA_TOKENS[3]
        pub_expired = EXTRA_TOKENS[4]
        pub_revoked = EXTRA_TOKENS[5]
        # Pure wrong-purpose ticket for free_key: watch token bound to free_key itself.
        pub_wrong_purpose_on_free = "watch-only-for-freekey-111122223333444455556666"

        self.assertEqual(register(control_addr, pub_live, key, "publish")[0], 200)
        self.assertEqual(register(control_addr, watch_wrong_key, other_key, "watch")[0], 200)
        self.assertEqual(register(control_addr, watch_expired, key, "watch", ttl_ms=200)[0], 200)
        self.assertEqual(register(control_addr, watch_revoked, key, "watch")[0], 200)
        self.assertEqual(revoke(control_addr, watch_revoked)[0], 200)
        self.assertEqual(register(control_addr, pub_wrong_key, other_key, "publish")[0], 200)
        self.assertEqual(register(control_addr, pub_expired, free_key, "publish", ttl_ms=200)[0], 200)
        self.assertEqual(register(control_addr, pub_revoked, free_key, "publish")[0], 200)
        self.assertEqual(revoke(control_addr, pub_revoked)[0], 200)
        self.assertEqual(register(control_addr, pub_wrong_purpose_on_free, free_key, "watch")[0], 200)
        time.sleep(0.3)  # let the 200 ms expired tickets pass expires_at_ms naturally

        # Start the healthy publisher on `key` and keep it publishing throughout.
        pub_sock = socket.create_connection(rtmp_addr, 2)
        self.addCleanup(pub_sock.close)
        rtmp_open_stream(pub_sock, "live")
        self.assertIn(b"NetStream.Publish.Start",
                      rtmp_send_publish(pub_sock, "matrix?token=" + pub_live))
        send_key_ready_frames(pub_sock)
        state = wait_for_state(control_addr, key, "ready", True)
        gen_before = state["generation"]

        # RTMP publish matrix against the FREE key: invalid tickets must all be rejected
        # with NetStream.Publish.Unauthorized and close the socket, never acquiring PublishRegistry.
        rtmp_free_cases = [
            ("missing", None),
            ("forged", forged),
            ("wrong-purpose", pub_wrong_purpose_on_free),
            ("wrong-key", pub_wrong_key),
            ("expired", pub_expired),
            ("revoked", pub_revoked),
        ]
        for label, token in rtmp_free_cases:
            with self.subTest(entry="rtmp-publish-free-key", kind=label):
                with socket.create_connection(rtmp_addr, 2) as sock:
                    rtmp_open_stream(sock, "live")
                    target = "unclaimed" + (f"?token={urllib.parse.quote(token, safe='')}" if token else "")
                    reply = rtmp_send_publish(sock, target)
                    self.assertIn(b"NetStream.Publish.Unauthorized", reply, (label, reply))
                    expect_eof(sock, timeout=3)
        st_free = stream_state(control_addr, free_key)[1]
        self.assertFalse(st_free["publishing"])
        self.assertEqual(st_free["subscribers"], 0)

        # Invalid credentials must also leave the already active publisher untouched.
        watch_only_live = "watch-only-live-777788889999000011112222"
        self.assertEqual(register(control_addr, watch_only_live, key, "watch")[0], 200)
        for label, token in [
            ("missing", None),
            ("forged", forged),
            ("wrong-purpose", watch_only_live),
            ("wrong-key", pub_wrong_key),
            ("expired", pub_expired),
            ("revoked", pub_revoked),
        ]:
            with self.subTest(entry="rtmp-publish-healthy-key", kind=label):
                with socket.create_connection(rtmp_addr, 2) as sock:
                    rtmp_open_stream(sock, "live")
                    target = "matrix" + (f"?token={urllib.parse.quote(token, safe='')}" if token else "")
                    reply = rtmp_send_publish(sock, target)
                    # publish purpose with wrong key/expired/revoked/missing/forged all fail authorize;
                    # only valid publish token on same key passes authorize (then BadName duplicate).
                    self.assertIn(b"NetStream.Publish.Unauthorized", reply, (label, reply))
                    expect_eof(sock, timeout=3)
        st = stream_state(control_addr, key)[1]
        self.assertTrue(st["publishing"])
        self.assertEqual(st["generation"], gen_before)
        self.assertEqual(st["subscribers"], 0)

        # HTTP watch matrix: pure wrong-purpose on `key` is pub_live (publish ticket bound to `key` itself).
        http_cases = [
            ("missing", None),
            ("forged", forged),
            ("wrong-purpose", pub_live),
            ("wrong-key", watch_wrong_key),
            ("expired", watch_expired),
            ("revoked", watch_revoked),
        ]
        playlist_templates = [
            ("flv", "/live/matrix.flv{q}"),
            ("hls-index-playlist", "/live/matrix/index.m3u8{q}"),
            ("hls-named-playlist", "/live/matrix.m3u8{q}"),
            ("hls-segment", "/live/matrix/1.ts{q}"),
        ]
        for entry_label, tmpl in playlist_templates:
            for case_label, token in http_cases:
                with self.subTest(entry=entry_label, kind=case_label):
                    query = "" if token is None else "?token=" + urllib.parse.quote(token, safe="")
                    with raw_http_get(http_addr, tmpl.format(q=query)) as sock:
                        http_status_and_eof(sock)
        self.assertEqual(stream_state(control_addr, key)[1]["subscribers"], 0)
        self.assertEqual(stream_state(control_addr, key)[1]["publishing"], True)

        # Healthy stream actually delivers the exact new media bytes/timestamps we publish now.
        good_watch = "watch-healthy-continue-token-abcdef0123456789abcdef"
        self.assertEqual(register(control_addr, good_watch, key, "watch")[0], 200)
        with raw_http_get(http_addr, f"/live/matrix.flv?token={good_watch}") as flv:
            reader = FlvChunkedReader(flv)
            self.assertEqual(wait_for_state(control_addr, key, "subscribers", 1)["subscribers"], 1)
            expected_live = []
            for seq in range(100, 112):
                ts = 3000 + (seq - 100) * 40
                body = make_unique_avc_pframe(seq, fill_size=500 + seq % 17)
                pub_sock.sendall(rtmp_chunk(6, 9, 1, body, ts=ts))
                expected_live.append((ts, body))
            reader.expect_video(expected_live, since=3000)

        # Valid watch tickets succeed on all four HTTP entry forms and playlist carries token on segment lines.
        for path in ("/live/matrix/index.m3u8", "/live/matrix.m3u8"):
            status, body = http_get(http_addr, path + f"?token={good_watch}")
            self.assertEqual(status, 200, (path, body))
            lines = body.decode("ascii").splitlines()
            segs = [ln for ln in lines if ".ts" in ln and not ln.startswith("#")]
            self.assertTrue(segs, body)
            self.assertTrue(all(ln.endswith(f"?token={good_watch}") for ln in segs), segs)
            seg_url_path = urllib.parse.urljoin(path, segs[0])
            st_seg, body_seg = http_get(http_addr, seg_url_path)
            self.assertEqual(st_seg, 200, (seg_url_path, st_seg))
            self.assertTrue(body_seg.startswith(b"\x47"))
        self.finish_server(proc, extra_forbidden=[watch_only_live, pub_wrong_purpose_on_free, good_watch])

    def test_ac03_fixture_scene_a_flv_and_hls_authenticated_delivery(self):
        """AC-03: real Scene A test-pattern/440Hz-tone sample is delivered over FLV and both HLS playlists.

        Proves the committed sample is exercised (not an unused binary): pushes its unmodified tag
        payloads via RTMP publish token, verifies HTTP-FLV yields exact video (ts, payload) records
        and both HLS playlist forms (`index.m3u8` and `<name>.m3u8`) embed the watch token in segment
        URLs whose `.ts` responses are valid 188-byte-aligned MPEG-TS packets starting with PAT (0x47).
        Real player decoding of the same fixture over authenticated HLS is verified separately by
        test-results/access-tests-20261225/hls_interop_verify.py (not a CTest dependency).
        """
        proc, rtmp_addr, http_addr, control_addr = self.start_server(self.free_port())
        key = "__defaultVhost__/live/scenea"
        pub_tok = TOKENS[0]
        watch_tok = EXTRA_TOKENS[0]
        self.assertEqual(register(control_addr, pub_tok, key, "publish")[0], 200)
        self.assertEqual(register(control_addr, watch_tok, key, "watch")[0], 200)

        tags = load_fixture_flv_tags()
        pub = socket.create_connection(rtmp_addr, 2)
        self.addCleanup(pub.close)
        rtmp_open_stream(pub, "live")
        self.assertIn(b"NetStream.Publish.Start",
                      rtmp_send_publish(pub, "scenea?token=" + pub_tok))

        # A cold request is a waiter, not a subscriber. Join after the first IDR and
        # check that the cached prefix and subsequent live tags form a single sequence.
        first_idr = next(i for i, (kind, _, data) in enumerate(tags)
                         if kind == 9 and data[:2] == b"\x17\x01")
        for kind, ts, payload in tags[:first_idr + 1]:
            pub.sendall(rtmp_chunk(6 if kind == 9 else 4, kind, 1, payload, ts=ts))
        wait_for_state(control_addr, key, "ready", True)
        with raw_http_get(http_addr, f"/live/scenea.flv?token={watch_tok}") as flv:
            flv_reader = FlvChunkedReader(flv)
            wait_for_state(control_addr, key, "subscribers", 1)
            for kind, ts, payload in tags[first_idr + 1:]:
                pub.sendall(rtmp_chunk(6 if kind == 9 else 4, kind, 1, payload, ts=ts))
            flv_reader.expect_video([(ts, payload) for kind, ts, payload in tags if kind == 9])

            # Fetch both playlist forms before closing publisher (window retains sealed segments).
            playlist_urls = []
            segment_urls = set()
            for path in ("/live/scenea/index.m3u8", "/live/scenea.m3u8"):
                status, body = http_get(http_addr, path + f"?token={watch_tok}")
                self.assertEqual(status, 200, (path, body))
                self.assertIn(b"#EXTM3U", body)
                lines = body.decode("ascii").splitlines()
                segs = [ln for ln in lines if ln and not ln.startswith("#")]
                self.assertTrue(segs, f"playlist has no segments: {body!r}")
                self.assertTrue(all(ln.endswith(f"?token={watch_tok}") for ln in segs), segs)
                for seg_line in segs:
                    # Fetch using the exact segment URL form from each playlist.
                    seg_url = urllib.parse.urljoin(path, seg_line)
                    st, ts_bytes = http_get(http_addr, seg_url)
                    self.assertEqual(st, 200, (seg_url, st))
                    self.assertGreater(len(ts_bytes), 188 * 20)
                    self.assertEqual(len(ts_bytes) % 188, 0, f"unaligned TS size {len(ts_bytes)}")
                    self.assertEqual(ts_bytes[0], 0x47)
                    self.assertTrue(all(ts_bytes[i] == 0x47 for i in range(0, len(ts_bytes), 188)),
                                    f"TS sync byte missing in {seg_url}")
                    # The first TS packet carries the PAT, with a zero pointer field.
                    self.assertEqual(((ts_bytes[1] & 0x1F) << 8) | ts_bytes[2], 0x0000, "first TS PID != PAT (0x0000)")
                    self.assertEqual(ts_bytes[4], 0x00)  # pointer_field
                    self.assertEqual(ts_bytes[5], 0x00)  # table_id == 0x00 (PAT)
                    segment_urls.add(seg_url)
                playlist_urls.append(path + f"?token={watch_tok}")

        # Recheck the exact URLs that were usable before revocation, with the stream still live.
        self.assertEqual(revoke(control_addr, watch_tok)[0], 200)
        for path in playlist_urls + sorted(segment_urls):
            with raw_http_get(http_addr, path) as sock:
                http_status_and_eof(sock)
        self.finish_server(proc)

    def test_ac04_revoked_watch_two_same_ticket_connections_and_other_ticket_media_continues(self):
        """AC-04: two active FLV connections on T1 both close on revoke; T2 keeps receiving real bytes/ts.

        Also asserts per-timestamp FLV payload delivery (not just connection/subscriber counts) and
        that HLS segment bytes requested after revocation by T1's token fail 403 while T2's HLS works.
        """
        proc, rtmp_addr, http_addr, control_addr = self.start_server(self.free_port())
        key = "__defaultVhost__/live/duo"
        pub = TOKENS[0]
        t1 = EXTRA_TOKENS[2]
        t2 = EXTRA_TOKENS[3]
        pub_new = TOKENS[1]
        self.assertEqual(register(control_addr, pub, key, "publish")[0], 200)
        self.assertEqual(register(control_addr, t1, key, "watch")[0], 200)
        self.assertEqual(register(control_addr, t2, key, "watch")[0], 200)

        pub_sock = socket.create_connection(rtmp_addr, 2)
        self.addCleanup(pub_sock.close)
        rtmp_open_stream(pub_sock, "live")
        self.assertIn(b"NetStream.Publish.Start", rtmp_send_publish(pub_sock, "duo?token=" + pub))
        send_key_ready_frames(pub_sock)
        wait_for_state(control_addr, key, "ready", True)

        t1_a = FlvChunkedReader(raw_http_get(http_addr, f"/live/duo.flv?token={t1}"))
        t1_b = FlvChunkedReader(raw_http_get(http_addr, f"/live/duo.flv?token={t1}"))
        t2_r = FlvChunkedReader(raw_http_get(http_addr, f"/live/duo.flv?token={t2}"))
        self.addCleanup(t1_a.sock.close)
        self.addCleanup(t1_b.sock.close)
        self.addCleanup(t2_r.sock.close)
        wait_for_state(control_addr, key, "subscribers", 3)

        sent_frames = []

        def send_unique_frame(seq):
            ts = 3000 + (seq - 1000) * 40
            body = make_unique_avc_pframe(seq, fill_size=600 + (seq % 13) * 37)
            pub_sock.sendall(rtmp_chunk(6, 9, 1, body, ts=ts))
            sent_frames.append((ts, body))

        # Pre-revocation batch.
        for seq in range(1000, 1012):
            send_unique_frame(seq)
        for reader in (t1_a, t1_b, t2_r):
            reader.expect_video(sent_frames, since=3000)

        # Revoke T1: BOTH connections attached to T1 must close.
        closed = revoke(control_addr, t1)[1]["closed"]
        self.assertEqual(closed, 2, f"expected both T1 connections closed, got {closed}")
        expect_eof(t1_a.sock, timeout=4)
        expect_eof(t1_b.sock, timeout=4)
        self.assertEqual(wait_for_state(control_addr, key, "subscribers", 1)["subscribers"], 1)
        self.assertEqual(revoke(control_addr, t1)[1]["closed"], 0)
        with raw_http_get(http_addr, f"/live/duo.flv?token={t1}") as sock:
            http_status_and_eof(sock)

        # Post-revocation batch: T2 must receive every exact (ts, payload) item-by-item in order.
        for seq in range(1012, 1028):
            send_unique_frame(seq)
        t2_r.expect_video(sent_frames, since=3000)

        # T2 HLS playlist + segment also continue working with its non-revoked ticket.
        status, pl = http_get(http_addr, f"/live/duo/index.m3u8?token={t2}")
        self.assertEqual(status, 200)
        seg_lines = [ln for ln in pl.decode().splitlines() if ln.endswith(f".ts?token={t2}")]
        self.assertTrue(seg_lines)
        s_status, s_body = http_get(http_addr, "/live/duo/" + seg_lines[-1])
        self.assertEqual(s_status, 200)
        self.assertTrue(s_body.startswith(b"\x47"))

        self.finish_server(proc)

    def test_ac06_publish_natural_expiry_ends_subscriptions_and_republish_generation(self):
        """AC-06: short-lived publish ticket expires naturally while publishing with active FLV viewer.

        Expects publisher socket close, publishing=false, viewer stream end, new publish with expired
        ticket rejected, and republish with a new valid publish ticket to obtain a strictly newer
        generation and become ready again.
        """
        proc, rtmp_addr, http_addr, control_addr = self.start_server(self.free_port())
        key = "__defaultVhost__/live/expiry"
        short_pub = EXTRA_TOKENS[4]
        pub_next = EXTRA_TOKENS[5]
        watch_tok = EXTRA_TOKENS[3]
        self.assertEqual(register(control_addr, short_pub, key, "publish", ttl_ms=1800)[0], 200)
        self.assertEqual(register(control_addr, pub_next, key, "publish")[0], 200)
        self.assertEqual(register(control_addr, watch_tok, key, "watch")[0], 200)

        pub_sock = socket.create_connection(rtmp_addr, 2)
        self.addCleanup(pub_sock.close)
        rtmp_open_stream(pub_sock, "live")
        self.assertIn(b"NetStream.Publish.Start", rtmp_send_publish(pub_sock, "expiry?token=" + short_pub))
        send_key_ready_frames(pub_sock)
        st = wait_for_state(control_addr, key, "ready", True)
        gen1 = st["generation"]

        with raw_http_get(http_addr, f"/live/expiry.flv?token={watch_tok}") as viewer:
            self.assertIn(b"200 OK", read_until(viewer, b"FLV"))
            self.assertEqual(wait_for_state(control_addr, key, "subscribers", 1)["subscribers"], 1)

            # Wait until after expiry and sweep for publisher socket close.
            expect_eof(pub_sock, timeout=5)
            wait_for_state(control_addr, key, "publishing", False, timeout=3)
            st_after = stream_state(control_addr, key)[1]
            self.assertFalse(st_after["ready"])
            self.assertEqual(st_after["subscribers"], 0)

            # Viewer must observe FLV chunked stream termination (0\r\n\r\n) followed by EOF.
            tail = bytearray()
            deadline = time.monotonic() + 4
            while time.monotonic() < deadline and b"0\r\n\r\n" not in tail:
                viewer.settimeout(max(0.05, deadline - time.monotonic()))
                try:
                    block = viewer.recv(65536)
                except socket.timeout:
                    continue
                if not block:
                    break
                tail.extend(block)
            self.assertIn(b"0\r\n\r\n", tail, f"missing chunked terminator on publish expiry: {bytes(tail[-64:])!r}")

        # Old expired ticket cannot republish (sweep or verify expiry must reject it).
        with socket.create_connection(rtmp_addr, 2) as old_pub:
            rtmp_open_stream(old_pub, "live")
            self.assertIn(b"NetStream.Publish.Unauthorized",
                          rtmp_send_publish(old_pub, "expiry?token=" + short_pub))
        self.assertEqual(stream_state(control_addr, key)[1]["publishing"], False)

        # New valid publish ticket succeeds with a strictly newer generation.
        with socket.create_connection(rtmp_addr, 2) as new_pub:
            rtmp_open_stream(new_pub, "live")
            self.assertIn(b"NetStream.Publish.Start",
                          rtmp_send_publish(new_pub, "expiry?token=" + pub_next))
            new_state = wait_for_state(control_addr, key, "publishing", True)
            self.assertGreater(new_state["generation"], gen1)
            send_key_ready_frames(new_pub)
            ready_state = wait_for_state(control_addr, key, "ready", True)
            self.assertEqual(ready_state["generation"], new_state["generation"])

        self.finish_server(proc)

    def _publish_large_hls_segments(self, rtmp_addr, pub_token, stream_name, num_segs):
        """Publish ~4 MB per segment, below the 8 MiB discard cap."""
        pub = socket.create_connection(rtmp_addr, 2)
        self.addCleanup(pub.close)
        rtmp_open_stream(pub, "live")
        reply = rtmp_send_publish(pub, f"{stream_name}?token={pub_token}")
        if b"NetStream.Publish.Start" not in reply:
            pub.close()
            raise AssertionError(f"publish failed: {reply!r}")
        pub.sendall(rtmp_chunk(2, 1, 0, struct.pack(">I", 65536), ts=0))
        pub.sendall(rtmp_chunk(6, 9, 1, make_avc_seq_header(), ts=0))
        pub.sendall(rtmp_chunk(4, 8, 1, make_aac_seq_header(), ts=0))
        for seg in range(num_segs + 1):
            base_ts = seg * 2200
            # IDR carrying 10 distinct 40 KB NALUs (~410 KB per frame, well within 2 MiB limit).
            nalus = []
            for n_idx in range(10):
                seed_byte = bytes([(seg * 13 + n_idx) & 0xFF or 0x33])
                n = b"\x65" + seed_byte * (40 * 1024)
                nalus.append(struct.pack(">I", len(n)) + n)
            idr_body = b"\x17\x01\x00\x00\x00" + b"".join(nalus)
            pub.sendall(rtmp_chunk(6, 9, 1, idr_body, ts=base_ts, chunk_size=65536))
            for k in range(1, 60):
                n = b"\x41" + bytes([(seg + k) & 0xFF]) * (60 * 1024)
                body = b"\x27\x01\x00\x00\x00" + struct.pack(">I", len(n)) + n
                pub.sendall(rtmp_chunk(6, 9, 1, body, ts=base_ts + k * 30, chunk_size=65536))
        return pub

    def test_ac04_ac06_hls_inflight_large_segment_aborts_on_revoke_and_expiry(self):
        """HLS in-flight multi-MB TS downloads must abort (not flush body) on revoke and natural expiry.

        Bounded sample (not a stress/DoS test): 4 ~4 MB segments (~16 MB total in memory), one slow-reader
        client with small SO_RCVBUF.
          - Client reads ONLY the HTTP header bytes (1 byte at a time, leaving all body bytes unread in
            the kernel socket buffer).
          - Revoke case: revoke immediately after headers, then start reading body bytes and count them.
          - Expiry case: sleep past expires_at_ms + sweep margin WITHOUT reading any body bytes, then
            start reading body bytes and count them.
          - Both must reach EOF or RST and deliver far fewer body bytes than Content-Length (i.e. the
            in-flight segment body is aborted rather than flushed after revoke/expiry).
        """
        proc, rtmp_addr, http_addr, control_addr = self.start_server(self.free_port())
        key = "__defaultVhost__/live/hlsinflight"
        pub_tok = TOKENS[0]
        watch_rev_tok = EXTRA_TOKENS[3]
        watch_exp_tok = EXTRA_TOKENS[5]
        self.assertEqual(register(control_addr, pub_tok, key, "publish")[0], 200)
        self.assertEqual(register(control_addr, watch_rev_tok, key, "watch")[0], 200)

        self._publish_large_hls_segments(rtmp_addr, pub_tok, "hlsinflight", num_segs=3)

        seg_base = None
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            status, pl = http_get(http_addr, f"/live/hlsinflight/index.m3u8?token={watch_rev_tok}")
            if status == 200 and b".ts" in pl:
                lines = [ln for ln in pl.decode().splitlines() if ".ts?token=" in ln]
                if lines:
                    seg_base = "/live/hlsinflight/" + lines[0].split("?", 1)[0]
                    break
            time.sleep(0.05)
        self.assertIsNotNone(seg_base, "no HLS segment published for large-segment test")

        full_status, full_body = http_get(http_addr, f"{seg_base}?token={watch_rev_tok}", timeout=4)
        self.assertEqual(full_status, 200)
        self.assertGreater(len(full_body), 3 * 1024 * 1024, f"expected multi-MB segment, got {len(full_body)}")
        expected_len = len(full_body)
        self.assertTrue(full_body.startswith(b"\x47"))

        # 1) Revocation: read headers only, revoke while body is still queued/in-flight, then read.
        s1 = raw_http_get(http_addr, f"{seg_base}?token={watch_rev_tok}", rcvbuf=32768)
        try:
            hdr = read_http_headers_only(s1)
            self.assertTrue(hdr.startswith(b"HTTP/1.1 200"), hdr)
            self.assertIn(f"Content-Length: {expected_len}".encode(), hdr)
            time.sleep(0.1)  # server fills socket buffer and blocks; Python has not read any body bytes
            status, closed_info = revoke(control_addr, watch_rev_tok)
            self.assertEqual(status, 200)
            self.assertEqual(closed_info["closed"], 1, closed_info)
            body_bytes, outcome, elapsed = drain_socket_until_closed(s1, timeout=3)
            self.assertIn(outcome, ("eof", "reset"), f"revoked in-flight HLS connection not closed: {outcome}")
            self.assertLess(
                body_bytes, expected_len // 2,
                f"revoked in-flight HLS delivered {body_bytes}/{expected_len} body bytes after revoke; "
                f"outcome={outcome} elapsed={elapsed:.3f}s (server flushed queued segment body)")
        finally:
            s1.close()

        with raw_http_get(http_addr, f"{seg_base}?token={watch_rev_tok}") as s:
            http_status_and_eof(s)

        # 2) Natural expiry: fresh short TTL, headers only, wait past expiry + sweep margin, THEN read.
        self.assertEqual(register(control_addr, watch_exp_tok, key, "watch", ttl_ms=2200)[0], 200)
        s2 = raw_http_get(http_addr, f"{seg_base}?token={watch_exp_tok}", rcvbuf=32768)
        try:
            hdr2 = read_http_headers_only(s2)
            self.assertTrue(hdr2.startswith(b"HTTP/1.1 200"), hdr2)
            self.assertIn(f"Content-Length: {expected_len}".encode(), hdr2)
            time.sleep(3.2)  # 2.2 s TTL + 1.0 s margin; zero body bytes read before this point
            body_bytes2, outcome2, elapsed2 = drain_socket_until_closed(s2, timeout=3)
            self.assertIn(outcome2, ("eof", "reset"), f"expired in-flight HLS connection not closed: {outcome2}")
            self.assertLess(
                body_bytes2, expected_len // 2,
                f"expired in-flight HLS delivered {body_bytes2}/{expected_len} post-expiry body bytes; "
                f"outcome={outcome2} elapsed={elapsed2:.3f}s (server flushed queued segment body after expiry)")
        finally:
            s2.close()

        with raw_http_get(http_addr, f"{seg_base}?token={watch_exp_tok}") as s:
            http_status_and_eof(s)

        self.finish_server(proc)


if __name__ == "__main__":
    unittest.main(verbosity=2)
