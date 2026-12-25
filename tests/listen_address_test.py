"""Black-box tests for configurable --listen binding, vhost normalization, and loopback isolation."""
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


@contextlib.contextmanager
def managed_process(*argv):
    process = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, bufsize=0)
    stderr_chunks = []
    stderr_lock = threading.Lock()

    def drain_stderr():
        while True:
            block = process.stderr.read(4096)
            if not block:
                return
            with stderr_lock:
                stderr_chunks.append(block)

    reader = threading.Thread(target=drain_stderr, daemon=True)
    reader.start()
    try:
        yield process, lambda: b"".join(stderr_chunks)
    finally:
        if process.poll() is None:
            process.kill()
        process.wait(timeout=5)
        reader.join(timeout=2)
        process.stdout.close()
        process.stderr.close()


def read_ready(process):
    with selectors.DefaultSelector() as events:
        events.register(process.stdout, selectors.EVENT_READ)
        if not events.select(timeout=5):
            raise TimeoutError("no startup result")
    line = process.stdout.readline()
    match = re.fullmatch(rb"READY (.+)\n", line)
    if not match:
        raise AssertionError(f"unexpected startup line {line!r}")
    urls = match.group(1).decode("ascii").split(" ")
    result = []
    for url in urls:
        u = re.fullmatch(r"(rtmp|http)://([0-9a-zA-Z.:\[\]]+):(\d+)", url)
        if not u or int(u.group(3)) == 0:
            raise AssertionError(f"bad ready url {url!r} in {line!r}")
        host = u.group(2)
        if host.startswith("0.0.0.0"):
            host = "127.0.0.1"
        result.append((host, int(u.group(3))))
    return line.decode("ascii").strip(), result


def non_loopback_ipv4():
    candidates = []
    try:
        out = subprocess.run(["ip", "-4", "-o", "addr", "show", "scope", "global"],
                             capture_output=True, text=True, timeout=3).stdout
        for line in out.splitlines():
            parts = line.split()
            # Skip loopback aliases such as WSL's lo 10.255.255.254/32.
            if len(parts) < 4 or parts[1] == "lo":
                continue
            m = re.search(r"inet (\d+\.\d+\.\d+\.\d+)/", line)
            if m and not m.group(1).startswith("127."):
                candidates.append(m.group(1))
    except Exception:
        pass
    if not candidates:
        try:
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
                s.connect(("8.8.8.8", 80))
                ip = s.getsockname()[0]
                if not ip.startswith("127."):
                    candidates.append(ip)
        except Exception:
            pass
    return candidates[0] if candidates else None


def expect_connect_refused(host, port):
    try:
        with socket.create_connection((host, port), timeout=1.0):
            raise AssertionError(f"expected connection refused on {host}:{port}")
    except ConnectionRefusedError:
        return
    except OSError as exc:
        raise AssertionError(f"expected ECONNREFUSED on {host}:{port}, got {exc!r}")


def free_loopback_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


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
            raise EOFError("unexpected eof")
        buf.extend(block)
    return bytes(buf)


def open_publisher(rtmp_addr, app, stream, token=None, tc_host=None):
    host, port = rtmp_addr
    tc_url = f"rtmp://{tc_host or host}:{port}/{app}"
    sock = socket.create_connection((host, port), timeout=3)
    sock.settimeout(3)
    c1 = bytes(i % 251 for i in range(1536))
    sock.sendall(b"\x03" + c1)
    s0s1s2 = recv_exact(sock, 3073)
    sock.sendall(s0s1s2[1:1537])

    connect_body = amf0_str("connect") + amf0_num(1) + amf0_obj(
        [("app", amf0_str(app)), ("tcUrl", amf0_str(tc_url))])
    sock.sendall(rtmp_chunk(3, 20, 0, connect_body))
    reply = sock.recv(4096)
    if b"NetConnection.Connect.Success" not in reply:
        sock.close()
        raise AssertionError(f"connect failed: {reply!r}")

    sock.sendall(rtmp_chunk(3, 20, 0, amf0_str("createStream") + amf0_num(2) + amf0_null()))
    reply = sock.recv(4096)
    if b"_result" not in reply:
        sock.close()
        raise AssertionError(f"createStream failed: {reply!r}")

    name = stream if token is None else f"{stream}?token={token}"
    pub_body = amf0_str("publish") + amf0_num(3) + amf0_null() + amf0_str(name) + amf0_str("live")
    sock.sendall(rtmp_chunk(8, 20, 1, pub_body))
    reply = sock.recv(4096)
    return sock, reply


def send_startup_media(pub):
    sps = b"\x67\x64\x00\x1f"
    pps = b"\x68\xeb\xe3"
    vcfg = (b"\x17\x00\x00\x00\x00\x01\x64\x00\x1f\xff\xe1"
            + struct.pack(">H", len(sps)) + sps + b"\x01" + struct.pack(">H", len(pps)) + pps)
    aac_cfg = b"\xaf\x00\x11\x90"
    nalu = b"\x65" + b"\x42" * 512
    idr = b"\x17\x01\x00\x00\x00" + struct.pack(">I", len(nalu)) + nalu
    pub.sendall(rtmp_chunk(6, 9, 1, vcfg, ts=0))
    pub.sendall(rtmp_chunk(4, 8, 1, aac_cfg, ts=0))
    pub.sendall(rtmp_chunk(6, 9, 1, idr, ts=0))


def http_request_head_and_some_body(addr, path, expect_200=True, headers=()):
    with socket.create_connection(addr, timeout=3) as sock:
        sock.settimeout(3)
        extra = "".join(f"{k}: {v}\r\n" for k, v in headers)
        req = f"GET {path} HTTP/1.1\r\nHost: {addr[0]}:{addr[1]}\r\n{extra}Connection: close\r\n\r\n"
        sock.sendall(req.encode("ascii"))
        buf = bytearray()
        while b"\r\n\r\n" not in buf:
            block = sock.recv(4096)
            if not block:
                break
            buf.extend(block)
        sep = buf.find(b"\r\n\r\n")
        head = bytes(buf[:sep]) if sep >= 0 else bytes(buf)
        body_start = sep + 4 if sep >= 0 else len(buf)
        while len(buf) < body_start + 200 and expect_200:
            block = sock.recv(65536)
            if not block:
                break
            buf.extend(block)
        return head, bytes(buf[body_start:])


class ListenAddressTest(unittest.TestCase):
    def test_ac16_invalid_listen_values_fail_fast(self):
        bad_values = ["localhost", "999.1.1.1", "::1", "", "256.0.0.1", " 127.0.0.1", "127.1", "0x7f000001"]
        for value in bad_values:
            with self.subTest(value=value):
                p = subprocess.run(
                    [SERVER, "--rtmp", "--listen", value, "--port", "0", "--http-port", "0"],
                    capture_output=True, timeout=5, check=False)
                self.assertNotEqual(p.returncode, 0)
                self.assertIn(b"START_FAILED", p.stderr)
                self.assertNotIn(b"READY", p.stdout)
                self.assertIn(b"--listen", p.stderr)

        dup = subprocess.run(
            [SERVER, "--rtmp", "--listen", "127.0.0.1", "--listen", "127.0.0.1",
             "--port", "0", "--http-port", "0"],
            capture_output=True, timeout=5, check=False)
        self.assertNotEqual(dup.returncode, 0)
        self.assertIn(b"START_FAILED", dup.stderr)

        edge_port = subprocess.run(
            [SERVER, "--role", "edge", "--origin", "127.0.0.1:8080", "--listen", "127.0.0.1",
             "--port", "19350", "--http-port", "0"],
            capture_output=True, timeout=5, check=False)
        self.assertNotEqual(edge_port.returncode, 0)

    def test_ac15_default_listen_remains_loopback_only(self):
        nonloop = non_loopback_ipv4()
        with managed_process(SERVER, "--rtmp", "--port", "0", "--http-port", "0") as (proc, _):
            line, addrs = read_ready(proc)
            self.assertTrue(line.startswith("READY rtmp://127.0.0.1:"), line)
            self.assertEqual(len(addrs), 2)
            expect_connect_refused("127.0.0.1", 1)  # sanity check helper
            if nonloop:
                expect_connect_refused(nonloop, addrs[1][1])
            proc.terminate()
            self.assertEqual(proc.wait(timeout=4), 0)

    @unittest.skipIf(non_loopback_ipv4() is None, "no non-loopback IPv4 available")
    def test_ac17_nonloopback_only_and_control_stays_loopback(self):
        ip = non_loopback_ipv4()
        ctl_port = free_loopback_port()
        args = [SERVER, "--rtmp", "--listen", ip, "--port", "0", "--http-port", "0",
                "--control-port", str(ctl_port), "--control-token", "ctl-secret-listen"]
        with managed_process(*args) as (proc, stderr_text):
            line, addrs = read_ready(proc)
            self.assertEqual(line, f"READY rtmp://{ip}:{addrs[0][1]} http://{ip}:{addrs[1][1]}")
            self.assertEqual(addrs[0][0], ip)
            expect_connect_refused("127.0.0.1", addrs[0][1])
            expect_connect_refused("127.0.0.1", addrs[1][1])

            # Control server must only listen on loopback, not on `ip`.
            expect_connect_refused(ip, ctl_port)
            with socket.create_connection(("127.0.0.1", ctl_port), timeout=2) as s:
                s.sendall(b"GET /control/v1/streams?stream_key=__defaultVhost__%2Flive%2FonA HTTP/1.1\r\n"
                          b"Host: 127.0.0.1\r\nX-Control-Token: ctl-secret-listen\r\n\r\n")
                resp = b""
                while b"\r\n\r\n" not in resp:
                    resp += s.recv(4096)
                self.assertIn(b"200 OK", resp)

            # Publish via non-loopback IP A (token query stripped from key) and play via IP A.
            now_ms = int(time.time() * 1000) + 60000
            body = f"token=pub-onA&stream_key=__defaultVhost__%2Flive%2FonA&purpose=publish&expires_at_ms={now_ms}"
            with socket.create_connection(("127.0.0.1", ctl_port), timeout=2) as s:
                req = (f"POST /control/v1/grants HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                       f"X-Control-Token: ctl-secret-listen\r\nContent-Length: {len(body)}\r\n"
                       f"Connection: close\r\n\r\n{body}")
                s.sendall(req.encode("ascii"))
                resp = s.recv(4096)
                self.assertIn(b"200 OK", resp, resp)

            pub, reply = open_publisher((ip, addrs[0][1]), "live", "onA", token="pub-onA", tc_host=ip)
            self.assertIn(b"NetStream.Publish.Start", reply)
            send_startup_media(pub)
            body = f"token=watch-onA&stream_key=__defaultVhost__%2Flive%2FonA&purpose=watch&expires_at_ms={now_ms}"
            with socket.create_connection(("127.0.0.1", ctl_port), timeout=2) as s:
                req = (f"POST /control/v1/grants HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                       f"X-Control-Token: ctl-secret-listen\r\nContent-Length: {len(body)}\r\n"
                       f"Connection: close\r\n\r\n{body}")
                s.sendall(req.encode("ascii"))
                self.assertIn(b"200 OK", s.recv(4096))
            try:
                head, body = http_request_head_and_some_body(
                    (ip, addrs[1][1]), "/live/onA.flv?token=watch-onA")
                self.assertIn(b"200 OK", head)
                self.assertIn(b"FLV\x01", body)
            finally:
                pub.close()
            self.assertNotIn(b"ctl-secret-listen", stderr_text())

    @unittest.skipIf(non_loopback_ipv4() is None, "no non-loopback IPv4 available")
    def test_ac18_wildcard_bind_and_cross_address_stream_key(self):
        ip = non_loopback_ipv4()
        with managed_process(SERVER, "--rtmp", "--listen", "0.0.0.0", "--port", "0",
                             "--http-port", "0") as (origin, _):
            line, addrs = read_ready(origin)
            self.assertEqual(line, f"READY rtmp://0.0.0.0:{addrs[0][1]} http://0.0.0.0:{addrs[1][1]}")
            rtmp_port, http_port = addrs[0][1], addrs[1][1]

            # Publisher connects via loopback while tcUrl carries non-loopback IP -> __defaultVhost__.
            pub, reply = open_publisher(("127.0.0.1", rtmp_port), "live", "wild", tc_host=ip)
            self.assertIn(b"NetStream.Publish.Start", reply)
            send_startup_media(pub)
            try:
                for viewer_host in ("127.0.0.1", ip):
                    head, body = http_request_head_and_some_body(
                        (viewer_host, http_port), "/live/wild.flv")
                    self.assertIn(b"200 OK", head, viewer_host)
                    self.assertIn(b"FLV\x01", body, viewer_host)

                pub2, reply2 = open_publisher(("127.0.0.1", rtmp_port), "live", "wild2", tc_host=ip)
                self.assertIn(b"NetStream.Publish.Start", reply2)
                try:
                    send_startup_media(pub2)
                    for viewer_host in (ip, "127.0.0.1"):
                        head, _ = http_request_head_and_some_body(
                            (viewer_host, http_port), "/live/wild2.flv")
                        self.assertIn(b"200 OK", head, viewer_host)
                finally:
                    pub2.close()

                # Edge listening on 0.0.0.0 pulling from Origin via non-loopback IP A:
                # upstream Host will be A:http_port, which must still normalize to __defaultVhost__.
                edge_args = [SERVER, "--role", "edge", "--origin", f"{ip}:{http_port}",
                             "--listen", "0.0.0.0", "--http-port", "0", "--origin-grace-ms", "100"]
                with managed_process(*edge_args) as (edge, _):
                    eline, eaddrs = read_ready(edge)
                    self.assertEqual(eline, f"READY http://0.0.0.0:{eaddrs[0][1]}")
                    eport = eaddrs[0][1]
                    for vh in ("127.0.0.1", ip):
                        head, body = http_request_head_and_some_body((vh, eport), "/live/wild.flv")
                        self.assertIn(b"200 OK", head, vh)
                        self.assertIn(b"FLV\x01", body, vh)
                    edge.terminate()
                    self.assertEqual(edge.wait(timeout=4), 0)
            finally:
                pub.close()
            origin.terminate()
            self.assertEqual(origin.wait(timeout=4), 0)

    def test_ac19_unbindable_address_and_port_conflict_fail_fast(self):
        ip = non_loopback_ipv4() or "127.0.0.1"
        # TEST-NET-1 address not assigned to local interfaces (assuming standard Linux host).
        unbindable = subprocess.run(
            [SERVER, "--rtmp", "--listen", "192.0.2.123", "--port", "0", "--http-port", "0"],
            capture_output=True, timeout=5, check=False)
        self.assertNotEqual(unbindable.returncode, 0)
        self.assertIn(b"START_FAILED", unbindable.stderr)
        self.assertNotIn(b"READY", unbindable.stdout)
        self.assertIn(b"192.0.2.123", unbindable.stderr)

        # Occupy an HTTP port on `ip`, ask StreamRelay to bind RTMP 0 (succeeds) and HTTP P (fails).
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as blocker:
            blocker.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            blocker.bind((ip, 0))
            blocker.listen(8)
            occupied_port = blocker.getsockname()[1]
            conflict = subprocess.run(
                [SERVER, "--rtmp", "--listen", ip, "--port", "0", "--http-port", str(occupied_port)],
                capture_output=True, timeout=5, check=False)
            self.assertNotEqual(conflict.returncode, 0)
            self.assertIn(b"START_FAILED", conflict.stderr)
            self.assertNotIn(b"READY", conflict.stdout)
            self.assertIn(b"http", conflict.stderr.lower())

        # After blocker closes, both ports must be immediately bindable again (no leaked listener).
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as probe:
            probe.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            probe.bind((ip, occupied_port))
            probe.listen(8)


if __name__ == "__main__":
    unittest.main()
