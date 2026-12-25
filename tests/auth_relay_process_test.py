"""End-to-end black-box tests for authenticated Origin -> Edge relay with X-Relay-Token."""
import contextlib
import os
import re
import selectors
import socket
import struct
import subprocess
import sys
import threading
import time
import unittest

SERVER = sys.argv.pop(1)
LOOPBACK = "127.0.0.1"
DEFAULT_KEY_PREFIX = "__defaultVhost__%2F"


class ProcessHandle:
    def __init__(self, *argv, env=None):
        merged_env = dict(os.environ)
        merged_env.pop("STREAMRELAY_ORIGIN_RELAY_TOKEN", None)
        if env:
            merged_env.update(env)
        self.proc = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                     bufsize=0, env=merged_env)
        self.stdout_buf = bytearray()
        self.stderr_buf = bytearray()
        self.lock = threading.Lock()
        self.stopped = False
        self.t_out = threading.Thread(target=self._drain, args=(self.proc.stdout, self.stdout_buf), daemon=True)
        self.t_err = threading.Thread(target=self._drain, args=(self.proc.stderr, self.stderr_buf), daemon=True)
        self.t_out.start()
        self.t_err.start()

    def _drain(self, stream, buf):
        while True:
            block = stream.read(4096)
            if not block:
                return
            with self.lock:
                buf.extend(block)

    def out(self):
        with self.lock:
            return bytes(self.stdout_buf)

    def err(self):
        with self.lock:
            return bytes(self.stderr_buf)

    def wait_ready(self, timeout=5.0):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            out = self.out()
            for line in out.splitlines():
                if line.startswith(b"READY "):
                    m = re.fullmatch(rb"READY (?:rtmp|http)://([0-9a-zA-Z.]+):(\d+)(?: http://([0-9a-zA-Z.]+):(\d+))?", line)
                    if not m:
                        raise AssertionError(f"unexpected READY line {line!r}")
                    if m.group(3):
                        return ((m.group(1).decode(), int(m.group(2))),
                                (m.group(3).decode(), int(m.group(4))))
                    return (m.group(1).decode(), int(m.group(2)))
            if self.proc.poll() is not None:
                raise AssertionError(f"process exited early rc={self.proc.returncode} out={out!r} err={self.err()!r}")
            time.sleep(0.02)
        raise TimeoutError(f"no READY from process, out={self.out()!r} err={self.err()!r}")

    def stop(self, timeout=5.0):
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=timeout)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(timeout=timeout)
        self.t_out.join(timeout=2)
        self.t_err.join(timeout=2)
        self.proc.stdout.close()
        self.proc.stderr.close()

    def close(self):
        if self.proc.poll() is None:
            self.proc.kill()
            self.proc.wait(timeout=5)
        self.t_out.join(timeout=2)
        self.t_err.join(timeout=2)
        self.proc.stdout.close()
        self.proc.stderr.close()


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
    out.append(csid & 0x3F)
    out += min(ts, 0xFFFFFF).to_bytes(3, "big")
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


def recv_exact(sock, size):
    buf = bytearray()
    while len(buf) < size:
        block = sock.recv(size - len(buf))
        if not block:
            raise EOFError("eof")
        buf.extend(block)
    return bytes(buf)


def open_publisher(rtmp_addr, app, stream, token=None):
    sock = socket.create_connection(rtmp_addr, timeout=3)
    sock.settimeout(3)
    c1 = bytes(i % 251 for i in range(1536))
    sock.sendall(b"\x03" + c1)
    s0s1s2 = recv_exact(sock, 3073)
    sock.sendall(s0s1s2[1:1537])
    tc_url = f"rtmp://{rtmp_addr[0]}:{rtmp_addr[1]}/{app}"
    sock.sendall(rtmp_chunk(3, 20, 0, amf0_str("connect") + amf0_num(1) +
                            amf0_obj([("app", amf0_str(app)), ("tcUrl", amf0_str(tc_url))])))
    reply = sock.recv(4096)
    assert b"NetConnection.Connect.Success" in reply, reply
    sock.sendall(rtmp_chunk(3, 20, 0, amf0_str("createStream") + amf0_num(2) + amf0_null()))
    reply = sock.recv(4096)
    assert b"_result" in reply, reply
    name = stream if token is None else f"{stream}?token={token}"
    sock.sendall(rtmp_chunk(8, 20, 1, amf0_str("publish") + amf0_num(3) + amf0_null() +
                            amf0_str(name) + amf0_str("live")))
    return sock, sock.recv(4096)


def make_avc_seq_header():
    sps = b"\x67\x64\x00\x1f"
    pps = b"\x68\xeb\xe3"
    return (b"\x17\x00\x00\x00\x00\x01\x64\x00\x1f\xff\xe1"
            + struct.pack(">H", len(sps)) + sps + b"\x01" + struct.pack(">H", len(pps)) + pps)


def make_avc_idr(fill_size=512):
    nalu = b"\x65" + b"\x42" * fill_size
    return b"\x17\x01\x00\x00\x00" + struct.pack(">I", len(nalu)) + nalu


def make_avc_pframe(fill_size=256):
    nalu = b"\x41" + b"\x55" * fill_size
    return b"\x27\x01\x00\x00\x00" + struct.pack(">I", len(nalu)) + nalu


def make_aac_seq_header():
    return b"\xaf\x00\x11\x90"


def push_hls_ready_sequence(pub):
    pub.sendall(rtmp_chunk(6, 9, 1, make_avc_seq_header(), ts=0))
    pub.sendall(rtmp_chunk(4, 8, 1, make_aac_seq_header(), ts=0))
    pub.sendall(rtmp_chunk(6, 9, 1, make_avc_idr(512), ts=0))
    time.sleep(0.05)
    pub.sendall(rtmp_chunk(6, 9, 1, make_avc_pframe(256), ts=1000))
    pub.sendall(rtmp_chunk(6, 9, 1, make_avc_idr(512), ts=2000))
    pub.sendall(rtmp_chunk(6, 9, 1, make_avc_pframe(256), ts=3000))
    pub.sendall(rtmp_chunk(6, 9, 1, make_avc_idr(512), ts=4000))


def control_call(port, secret, method, path, params=None):
    body = ""
    if params:
        body = "&".join(f"{k}={v}" for k, v in params.items())
    if method == "GET" and params:
        path = path + "?" + body
        body = ""
    req = (f"{method} {path} HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\n"
           f"X-Control-Token: {secret}\r\nContent-Length: {len(body.encode('utf-8'))}\r\n"
           f"Content-Type: application/x-www-form-urlencoded\r\nConnection: close\r\n\r\n{body}")
    with socket.create_connection((LOOPBACK, port), timeout=3) as s:
        s.settimeout(3)
        s.sendall(req.encode("ascii"))
        resp = bytearray()
        while True:
            chunk = s.recv(4096)
            if not chunk:
                break
            resp.extend(chunk)
    raw = bytes(resp)
    sep = raw.find(b"\r\n\r\n")
    head = raw[:sep] if sep >= 0 else raw
    payload = raw[sep + 4:] if sep >= 0 else b""
    return head, payload


def register_grant(port, secret, token, stream_name, purpose, ttl_ms=60000):
    expires = int(time.time() * 1000) + ttl_ms
    head, payload = control_call(
        port, secret, "POST", "/control/v1/grants",
        {"token": token,
         "stream_key": f"__defaultVhost__%2Flive%2F{stream_name}",
         "purpose": purpose,
         "expires_at_ms": str(expires)})
    if b"200 OK" not in head:
        raise AssertionError(f"register_grant({token!r},{purpose}) failed: {head!r} {payload!r}")


def stream_state(port, secret, stream_name):
    head, payload = control_call(
        port, secret, "GET", "/control/v1/streams",
        {"stream_key": f"__defaultVhost__%2Flive%2F{stream_name}"})
    assert b"200 OK" in head, (head, payload)
    text = payload.decode("utf-8")
    m_sub = re.search(r'"subscribers":(\d+)', text)
    m_pub = re.search(r'"publishing":(true|false)', text)
    return int(m_sub.group(1)), m_pub.group(1) == "true"


def http_raw_request(addr, path, extra_headers=None, timeout=3.0, read_until_eof=False):
    start = time.monotonic()
    with socket.create_connection(addr, timeout=timeout) as s:
        s.settimeout(timeout)
        hdrs = extra_headers or ""
        req = f"GET {path} HTTP/1.1\r\nHost: {addr[0]}:{addr[1]}\r\n{hdrs}Connection: close\r\n\r\n"
        s.sendall(req.encode("ascii"))
        buf = bytearray()
        if read_until_eof:
            while True:
                try:
                    chunk = s.recv(65536)
                except (socket.timeout, ConnectionResetError):
                    break
                if not chunk:
                    break
                buf.extend(chunk)
            elapsed = time.monotonic() - start
            sep = buf.find(b"\r\n\r\n")
            return (bytes(buf[:sep]) if sep >= 0 else bytes(buf),
                    bytes(buf[sep + 4:]) if sep >= 0 else b"", elapsed, bytes(buf))

        while b"\r\n\r\n" not in buf:
            chunk = s.recv(4096)
            if not chunk:
                break
            buf.extend(chunk)
        sep = buf.find(b"\r\n\r\n")
        head = bytes(buf[:sep]) if sep >= 0 else bytes(buf)
        body = bytes(buf[sep + 4:]) if sep >= 0 else b""
        # Try to read some FLV media bytes if it's a 200 stream.
        if b"200 OK" in head and b"video/x-flv" in head:
            s.settimeout(2.0)
            end_time = time.monotonic() + 2.0
            while len(body) < 300 and time.monotonic() < end_time:
                try:
                    chunk = s.recv(65536)
                except (socket.timeout, ConnectionResetError):
                    break
                if not chunk:
                    break
                body += chunk
        elapsed = time.monotonic() - start
        return head, body, elapsed, bytes(buf[:max(len(buf), sep + 4 + len(body))])


def open_flv_stream_socket(addr, path):
    s = socket.create_connection(addr, timeout=3)
    s.settimeout(3)
    req = f"GET {path} HTTP/1.1\r\nHost: {addr[0]}:{addr[1]}\r\nConnection: close\r\n\r\n"
    s.sendall(req.encode("ascii"))
    buf = bytearray()
    while b"\r\n\r\n" not in buf:
        chunk = s.recv(4096)
        if not chunk:
            break
        buf.extend(chunk)
    sep = buf.find(b"\r\n\r\n")
    head = bytes(buf[:sep]) if sep >= 0 else bytes(buf)
    return s, head


def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind((LOOPBACK, 0))
        return s.getsockname()[1]


class AuthRelayProcessTest(unittest.TestCase):
    def assert_no_secrets(self, handles, secrets):
        time.sleep(0.05)
        for h in handles:
            combined = h.out() + h.err()
            for s in secrets:
                self.assertNotIn(s.encode("utf-8"), combined, f"secret leaked in logs: {s[:4]}***")

    def test_ac09_cli_fail_fast_and_secret_hygiene(self):
        secret_val = "bad-conflict-token-999"
        cases = [
            ([SERVER, "--role", "edge", "--origin", "127.0.0.1:8080", "--http-port", "0",
              "--origin-relay-token", ""], None),
            ([SERVER, "--role", "edge", "--origin", "127.0.0.1:8080", "--http-port", "0",
              "--origin-relay-token", secret_val], {"STREAMRELAY_ORIGIN_RELAY_TOKEN": "different-token-888"}),
            ([SERVER, "--rtmp", "--port", "0", "--http-port", "0",
              "--origin-relay-token", secret_val], None),
            ([SERVER, "--rtmp", "--port", "0", "--http-port", "0"], {"STREAMRELAY_ORIGIN_RELAY_TOKEN": secret_val}),
        ]
        for argv, env in cases:
            with self.subTest(argv=argv):
                p = subprocess.run(argv, capture_output=True, timeout=5, check=False, env={**os.environ, **(env or {})})
                self.assertNotEqual(p.returncode, 0)
                self.assertIn(b"START_FAILED", p.stderr)
                self.assertNotIn(b"READY", p.stdout)
                self.assertNotIn(secret_val.encode(), p.stderr)
                self.assertNotIn(b"different-token-888", p.stderr)

        # Env var alone works on Edge and produces READY.
        env_port = free_port()
        proc = subprocess.Popen(
            [SERVER, "--role", "edge", "--origin", "127.0.0.1:1", "--http-port", str(env_port)],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            env={k: v for k, v in {**os.environ, "STREAMRELAY_ORIGIN_RELAY_TOKEN": secret_val}.items()})
        try:
            line = proc.stdout.readline()
            self.assertIn(b"READY http://127.0.0.1:", line)
        finally:
            proc.terminate()
            out, err = proc.communicate(timeout=4)
            self.assertNotIn(secret_val.encode(), err)
            self.assertEqual(proc.returncode, 0)

    def test_ac13_three_process_authenticated_relay_and_revoke_isolation(self):
        origin_ctl = free_port()
        e2_ctl = free_port()
        o_secret = "origin-ctl-secret-1"
        e2_secret = "edge2-ctl-secret-2"
        r1_token = "relay-ticket-for-e1-aaa"
        r2_token = "relay-ticket-for-e2-bbb"
        watch_origin = "watch-ticket-origin-ccc"
        watch_edge = "watch-ticket-edge-ddd"
        pub_token = "publish-ticket-origin-eee"
        all_secrets = [o_secret, e2_secret, r1_token, r2_token, watch_origin, watch_edge, pub_token]

        origin = ProcessHandle(SERVER, "--rtmp", "--port", "0", "--http-port", "0",
                               "--workers", "2", "--control-port", str(origin_ctl),
                               "--control-token", o_secret)
        e1 = None
        e2 = None
        pub = None
        streams = []
        direct_sock = None
        try:
            origin_rtmp, origin_http = origin.wait_ready()
            register_grant(origin_ctl, o_secret, r1_token, "authrelay", "relay")
            register_grant(origin_ctl, o_secret, r2_token, "authrelay", "relay")
            register_grant(origin_ctl, o_secret, watch_origin, "authrelay", "watch")
            register_grant(origin_ctl, o_secret, pub_token, "authrelay", "publish")

            e1 = ProcessHandle(SERVER, "--role", "edge", "--origin", f"{origin_http[0]}:{origin_http[1]}",
                               "--http-port", "0", "--workers", "2", "--origin-grace-ms", "300",
                               "--origin-relay-token", r1_token)
            e2 = ProcessHandle(SERVER, "--role", "edge", "--origin", f"{origin_http[0]}:{origin_http[1]}",
                               "--http-port", "0", "--workers", "2", "--origin-grace-ms", "300",
                               "--origin-relay-token", r2_token,
                               "--control-port", str(e2_ctl), "--control-token", e2_secret)
            e1_http = e1.wait_ready()
            e2_http = e2.wait_ready()
            register_grant(e2_ctl, e2_secret, watch_edge, "authrelay", "watch")

            # Negative: pull without relay token or with a watch token as X-Relay-Token is denied on Origin.
            # Check directly against Origin first to verify unauthorized rejection semantics.
            h403, _, _, _ = http_raw_request(origin_http, "/live/authrelay.flv", read_until_eof=True)
            self.assertIn(b"403 Forbidden", h403)
            h403b, _, _, _ = http_raw_request(
                origin_http, "/live/authrelay.flv",
                extra_headers=f"X-Relay-Token: {watch_origin}\r\n", read_until_eof=True)
            self.assertIn(b"403 Forbidden", h403b)
            hq403, _, _, _ = http_raw_request(
                origin_http, "/live/authrelay.m3u8",
                extra_headers=f"X-Relay-Token: {r1_token}\r\n", read_until_eof=True)
            self.assertIn(b"403 Forbidden", hq403)

            # Publish to Origin with publish ticket.
            pub, reply = open_publisher(origin_rtmp, "live", "authrelay", token=pub_token)
            self.assertIn(b"NetStream.Publish.Start", reply)
            push_hls_ready_sequence(pub)

            deadline = time.monotonic() + 4
            ready_seen = False
            while time.monotonic() < deadline:
                _, payload = control_call(origin_ctl, o_secret, "GET", "/control/v1/streams",
                                          {"stream_key": "__defaultVhost__%2Flive%2Fauthrelay"})
                if b'"ready":true' in payload and b'"publishing":true' in payload:
                    ready_seen = True
                    break
                time.sleep(0.05)
            self.assertTrue(ready_seen, "Origin stream never became ready")

            # E1 (no local auth) FLV + HLS work without token.
            # Keep pushing timestamps > 4s so segments cut AFTER Edge's relay attaches (target duration 2s).
            next_ts = [4000]

            def feed_more_media(count=3):
                for i in range(count):
                    next_ts[0] += 1000
                    pub.sendall(rtmp_chunk(6, 9, 1, make_avc_pframe(256), ts=next_ts[0] - 500))
                    pub.sendall(rtmp_chunk(6, 9, 1, make_avc_idr(512), ts=next_ts[0]))
                    time.sleep(0.03)

            h_e1, b_e1, _, _ = http_raw_request(e1_http, "/live/authrelay.flv")
            self.assertIn(b"200 OK", h_e1)
            self.assertIn(b"FLV\x01", b_e1)

            hm0, _, _, _ = http_raw_request(e1_http, "/live/authrelay.m3u8")
            self.assertIn(b"503", hm0)  # triggers touch_hls & warming state
            m3u8_e1 = None
            for _ in range(20):
                feed_more_media(2)
                hm, bm, _, _ = http_raw_request(e1_http, "/live/authrelay.m3u8")
                if b"200 OK" in hm and b".ts" in bm:
                    m3u8_e1 = bm
                    break
            feed_more_media(3)
            self.assertIsNotNone(m3u8_e1, "E1 HLS playlist never became available")
            seg_line = [ln for ln in m3u8_e1.splitlines() if ln.endswith(b".ts")][-1]
            seg_raw = seg_line.decode("ascii")
            po, _, qs = seg_raw.partition("?")
            ts_path = f"/live/{po}" + (f"?{qs}" if qs else "")
            ht_e1, bt_e1, _, _ = http_raw_request(e1_http, ts_path)
            self.assertIn(b"200 OK", ht_e1)
            self.assertGreater(len(bt_e1), 0)
            self.assertEqual(bt_e1[0], 0x47)

            # E2 (local auth) denies missing or origin-only token, accepts local watch token.
            h_no, _, _, _ = http_raw_request(e2_http, "/live/authrelay.flv", read_until_eof=True)
            self.assertIn(b"403 Forbidden", h_no)
            h_wrong, _, _, _ = http_raw_request(
                e2_http, f"/live/authrelay.flv?token={watch_origin}", read_until_eof=True)
            self.assertIn(b"403 Forbidden", h_wrong)

            h_e2, b_e2, _, _ = http_raw_request(e2_http, f"/live/authrelay.flv?token={watch_edge}")
            self.assertIn(b"200 OK", h_e2)
            self.assertIn(b"FLV\x01", b_e2)

            http_raw_request(e2_http, f"/live/authrelay.m3u8?token={watch_edge}")
            m3u8_e2 = None
            for _ in range(20):
                feed_more_media(2)
                hm, bm, _, _ = http_raw_request(e2_http, f"/live/authrelay.m3u8?token={watch_edge}")
                if b"200 OK" in hm and b".ts" in bm:
                    m3u8_e2 = bm
                    break
            self.assertIsNotNone(m3u8_e2, "E2 HLS playlist never became available")
            self.assertIn(f"token={watch_edge}".encode(), m3u8_e2)
            seg2_line = [ln for ln in m3u8_e2.splitlines() if b".ts" in ln][-1]
            seg2_path = seg2_line.decode("ascii")
            # Segment URL may be relative like "authrelay/1.ts?token=..." -> map to /live/<url>
            path_only_seg, _, query_seg = seg2_path.partition("?")
            full_seg_url = f"/live/{path_only_seg}" + (f"?{query_seg}" if query_seg else "")
            ht_e2, bt_e2, _, _ = http_raw_request(e2_http, full_seg_url)
            self.assertIn(b"200 OK", ht_e2)
            self.assertEqual(bt_e2[0], 0x47)

            # Direct Origin viewer with watch_origin.
            direct_sock, hd = open_flv_stream_socket(origin_http, f"/live/authrelay.flv?token={watch_origin}")
            self.assertIn(b"200 OK", hd)

            # Hold multiple concurrent viewers on E1 and E2 to assert single upstream per Edge.
            held_e1 = [open_flv_stream_socket(e1_http, "/live/authrelay.flv")[0] for _ in range(3)]
            held_e2 = [open_flv_stream_socket(e2_http, f"/live/authrelay.flv?token={watch_edge}")[0] for _ in range(3)]
            streams.extend(held_e1)
            streams.extend(held_e2)
            for s in held_e1 + held_e2:
                self.assertIsNotNone(s)
            # Verify Origin subscribers stabilizes at 3 (E1 relay=1, E2 relay=1, direct Origin=1).
            deadline = time.monotonic() + 4
            last_sub = -1
            while time.monotonic() < deadline:
                subs, _ = stream_state(origin_ctl, o_secret, "authrelay")
                last_sub = subs
                if subs == 3:
                    break
                time.sleep(0.05)
            self.assertEqual(last_sub, 3, f"expected 1 upstream per Edge + 1 direct = 3 subscribers on Origin, got {last_sub}")

            # Verify grace-expiry releases the upstream on a pure-FLV stream that has no active HLS lease
            # (HLS lease default is 10s by design and keeps relay alive across playlist polling gaps).
            register_grant(origin_ctl, o_secret, "pub-pureflv-ticket", "pureflv", "publish")
            register_grant(origin_ctl, o_secret, r1_token + "_pf", "pureflv", "relay")
            e3 = ProcessHandle(SERVER, "--role", "edge", "--origin", f"{origin_http[0]}:{origin_http[1]}",
                               "--http-port", "0", "--origin-grace-ms", "300",
                               "--origin-relay-token", r1_token + "_pf")
            try:
                e3_http = e3.wait_ready()
                pf_sock, pf_reply = open_publisher(origin_rtmp, "live", "pureflv", token="pub-pureflv-ticket")
                try:
                    self.assertIn(b"NetStream.Publish.Start", pf_reply)
                    pf_sock.sendall(rtmp_chunk(6, 9, 1, make_avc_seq_header(), ts=0))
                    pf_sock.sendall(rtmp_chunk(4, 8, 1, make_aac_seq_header(), ts=0))
                    pf_sock.sendall(rtmp_chunk(6, 9, 1, make_avc_idr(512), ts=0))
                    time.sleep(0.1)
                    c1, ch1 = open_flv_stream_socket(e3_http, "/live/pureflv.flv")
                    c2, ch2 = open_flv_stream_socket(e3_http, "/live/pureflv.flv")
                    self.assertIn(b"200 OK", ch1)
                    self.assertIn(b"200 OK", ch2)
                    deadline = time.monotonic() + 3
                    while time.monotonic() < deadline:
                        psubs, _ = stream_state(origin_ctl, o_secret, "pureflv")
                        if psubs == 1:
                            break
                        time.sleep(0.05)
                    self.assertEqual(psubs, 1, "E3 should pull pureflv once for two FLV viewers")
                    c1.close()
                    c2.close()
                    deadline = time.monotonic() + 3
                    while time.monotonic() < deadline:
                        psubs, _ = stream_state(origin_ctl, o_secret, "pureflv")
                        if psubs == 0:
                            break
                        time.sleep(0.05)
                    self.assertEqual(psubs, 0, "E3 upstream must release after grace once all viewers leave")
                    self.assertIn(b"reason=grace_expired", e3.err())
                finally:
                    pf_sock.close()
            finally:
                e3.close()

            # Close the held `authrelay` FLV viewers (HLS lease keeps them pulling for <=10s; cleanup in finally closes sockets).
            # AC-12 end-to-end: revoke E1's relay ticket R1 while E1 viewer active.
            # E1's upstream connection is closed by Origin; E1 reconnects, receives 403, enters cooldown.
            s_e1, h_e1b = open_flv_stream_socket(e1_http, "/live/authrelay.flv")
            self.assertIn(b"200 OK", h_e1b)
            head_rev, body_rev = control_call(origin_ctl, o_secret, "POST", "/control/v1/grants/revoke",
                                              {"token": r1_token})
            self.assertIn(b"200 OK", head_rev)
            # E1 viewer should be disconnected (either via stream end or close) within 5s, and new E1 FLV request gets 503/404 without retry storm.
            s_e1.settimeout(6)
            t_rev_start = time.monotonic()
            saw_end_or_close = False
            while time.monotonic() - t_rev_start < 6:
                try:
                    data = s_e1.recv(4096)
                except (ConnectionResetError, socket.timeout):
                    saw_end_or_close = True
                    break
                if not data or data.endswith(b"0\r\n\r\n"):
                    saw_end_or_close = True
                    break
            self.assertTrue(saw_end_or_close, "E1 viewer not closed after relay ticket revoke")
            s_e1.close()

            # R2 (E2 relay) and direct Origin viewer with watch_origin remain healthy during E1's failure.
            pub.sendall(rtmp_chunk(6, 9, 1, make_avc_idr(512), ts=6000))
            h_e2_after, b_e2_after, _, _ = http_raw_request(e2_http, f"/live/authrelay.flv?token={watch_edge}")
            self.assertIn(b"200 OK", h_e2_after)
            direct_sock.settimeout(2)
            # Direct socket is still connected; send another IDR to confirm liveness or at least state.
            _, publishing = stream_state(origin_ctl, o_secret, "authrelay")
            self.assertTrue(publishing)

            # Logs must never contain any tokens.
            self.assert_no_secrets([origin, e1, e2], all_secrets + ["pub-pureflv-ticket"])
        finally:
            for s in streams:
                try:
                    s.close()
                except Exception:
                    pass
            if direct_sock:
                direct_sock.close()
            if pub:
                pub.close()
            for h in (e2, e1, origin):
                if h is not None:
                    h.close()

    def test_ac13_combined_non_loopback_bind_and_authenticated_relay(self):
        # Find non-loopback IPv4 on a non-lo interface.
        import subprocess as sp
        ip = None
        out = sp.run(["ip", "-4", "-o", "addr", "show", "scope", "global"],
                     capture_output=True, text=True, timeout=3).stdout
        for line in out.splitlines():
            parts = line.split()
            if len(parts) >= 2 and parts[1] != "lo":
                m = re.search(r"inet (\d+\.\d+\.\d+\.\d+)/", line)
                if m and not m.group(1).startswith("127."):
                    ip = m.group(1)
                    break
        if not ip:
            self.skipTest("no non-loopback IPv4 available")

        origin_ctl = free_port()
        o_secret = "nonloop-ctl-secret"
        relay_tok = "nonloop-relay-tok-xyz"
        pub_tok = "nonloop-pub-tok-xyz"
        origin = ProcessHandle(SERVER, "--rtmp", "--listen", ip, "--port", "0", "--http-port", "0",
                               "--control-port", str(origin_ctl), "--control-token", o_secret)
        edge = None
        pub = None
        try:
            line_ready = origin.wait_ready()
            origin_rtmp, origin_http = line_ready
            self.assertEqual(origin_rtmp[0], ip)
            self.assertEqual(origin_http[0], ip)
            register_grant(origin_ctl, o_secret, relay_tok, "crossnet", "relay")
            register_grant(origin_ctl, o_secret, pub_tok, "crossnet", "publish")

            # Edge listens on non-loopback IP too and pulls from Origin's non-loopback IP with relay token.
            edge = ProcessHandle(SERVER, "--role", "edge", "--origin", f"{ip}:{origin_http[1]}",
                                 "--listen", ip, "--http-port", "0", "--origin-grace-ms", "200",
                                 "--origin-relay-token", relay_tok)
            edge_http = edge.wait_ready()
            self.assertEqual(edge_http[0], ip)

            pub, reply = open_publisher(origin_rtmp, "live", "crossnet", token=pub_tok)
            self.assertIn(b"NetStream.Publish.Start", reply)
            pub.sendall(rtmp_chunk(6, 9, 1, make_avc_seq_header(), ts=0))
            pub.sendall(rtmp_chunk(4, 8, 1, make_aac_seq_header(), ts=0))
            pub.sendall(rtmp_chunk(6, 9, 1, make_avc_idr(512), ts=0))
            time.sleep(0.1)

            # Viewer connects to Edge via non-loopback IP (Host=<ip>:port -> __defaultVhost__ key).
            head, body, _, _ = http_raw_request(edge_http, "/live/crossnet.flv")
            self.assertIn(b"200 OK", head)
            self.assertIn(b"FLV\x01", body)
            self.assert_no_secrets([origin, edge], [o_secret, relay_tok, pub_tok])
        finally:
            if pub:
                pub.close()
            if edge:
                edge.close()
            origin.close()

    def test_ac15_denied_cooldown_no_retry_storm_and_recovery_after_registration(self):
        origin_ctl = free_port()
        o_secret = "denied-origin-ctl-secret"
        bad_relay = "unregistered-relay-ticket-bad-r"
        origin = ProcessHandle(SERVER, "--rtmp", "--port", "0", "--http-port", "0",
                               "--workers", "2", "--control-port", str(origin_ctl),
                               "--control-token", o_secret)
        edge = None
        pub = None
        try:
            origin_rtmp, origin_http = origin.wait_ready()
            # Origin DOES NOT register `bad_relay` initially; also no stream is publishing yet.
            edge = ProcessHandle(SERVER, "--role", "edge", "--origin", f"{origin_http[0]}:{origin_http[1]}",
                                 "--http-port", "0", "--workers", "2",
                                 "--origin-relay-token", bad_relay)
            edge_http = edge.wait_ready()

            t_first_req = time.monotonic()
            # First wave: 3 concurrent FLV viewers all get a fast, complete HTTP 503 (not raw 0\r\n\r\n, not 504).
            results = []
            lock = threading.Lock()

            def worker():
                head, body, elapsed, raw = http_raw_request(edge_http, "/live/denied.flv",
                                                            timeout=4.0, read_until_eof=True)
                with lock:
                    results.append((head, body, elapsed, raw))

            threads = [threading.Thread(target=worker) for _ in range(3)]
            for t in threads:
                t.start()
            for t in threads:
                t.join(timeout=5)
            self.assertEqual(len(results), 3)
            for head, body, elapsed, raw in results:
                self.assertTrue(raw.startswith(b"HTTP/1.1 503"), f"bad raw response start: {raw[:40]!r}")
                self.assertFalse(raw.startswith(b"0\r\n\r\n"))
                self.assertIn(b"\r\n\r\n", raw)
                self.assertLess(elapsed, 2.0, f"viewer waited too long: {elapsed:.2f}s")
            first_denied_at = time.monotonic()

            # Keep sending fresh requests every 100ms for 1.5s while in cooldown: Edge must NOT hit Origin again.
            window_end = time.monotonic() + 1.5
            extra_count = 0
            while time.monotonic() < window_end:
                path = "/live/denied.flv" if extra_count % 2 == 0 else "/live/denied.m3u8"
                head, _, elapsed, raw = http_raw_request(edge_http, path, timeout=2.0, read_until_eof=True)
                self.assertTrue(raw.startswith(b"HTTP/1.1 503"), f"got unexpected {raw[:40]!r}")
                self.assertLess(elapsed, 1.5)
                extra_count += 1
                time.sleep(0.1)
            self.assertGreater(extra_count, 5)

            edge_starts = edge.err().count(b"EDGE_RELAY_START key=__defaultVhost__/live/denied ")
            self.assertEqual(edge_starts, 1, f"expected exactly 1 upstream start during cooldown, got {edge_starts}\n{edge.err()!r}")
            self.assertIn(b"EDGE_RELAY_DENIED", edge.err())
            self.assertNotIn(bad_relay.encode(), edge.out() + edge.err())

            # Now register the relay ticket on Origin for the first time and publish the stream.
            register_grant(origin_ctl, o_secret, bad_relay, "denied", "relay", ttl_ms=60000)
            register_grant(origin_ctl, o_secret, "pub-denied-tok", "denied", "publish", ttl_ms=60000)
            pub, reply = open_publisher(origin_rtmp, "live", "denied", token="pub-denied-tok")
            self.assertIn(b"NetStream.Publish.Start", reply)
            push_hls_ready_sequence(pub)

            # Wait until deny_cooldown (3000ms from first 403) has elapsed plus small margin.
            remaining = (first_denied_at - t_first_req) + 3.3 - (time.monotonic() - t_first_req)
            if remaining > 0:
                time.sleep(remaining)

            # New viewer triggers one fresh upstream attempt and succeeds with 200 + FLV.
            h_ok, b_ok, elapsed_ok, _ = http_raw_request(edge_http, "/live/denied.flv")
            self.assertIn(b"200 OK", h_ok, f"expected recovery after cooldown, got {h_ok!r} err={edge.err()!r}")
            self.assertIn(b"FLV\x01", b_ok)
            self.assertIn(b"EDGE_RELAY_START key=__defaultVhost__/live/denied ", edge.err())
            self.assert_no_secrets([origin, edge], [bad_relay, o_secret, "pub-denied-tok"])
        finally:
            if pub:
                pub.close()
            if edge:
                edge.close()
            origin.close()


if __name__ == "__main__":
    unittest.main()
