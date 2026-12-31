"""StreamRelay black-box RTMP & HTTP-FLV process tests. Only the server executable is passed in."""
import contextlib
import os
import re
import resource
import selectors
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
import unittest

SERVER = sys.argv.pop(1)
HOST = "127.0.0.1"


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


def ready(process):
    with selectors.DefaultSelector() as events:
        events.register(process.stdout, selectors.EVENT_READ)
        if not events.select(timeout=5):
            raise TimeoutError("no startup result")
    line = process.stdout.readline()
    pattern = (rb"READY rtmp://" + HOST.replace(".", r"\.").encode() + rb":(\d+) "
               + b"http" + rb"://" + HOST.replace(".", r"\.").encode() + rb":(\d+)\n")
    match = re.fullmatch(pattern, line)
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
        sock.settimeout(remaining)
        block = sock.recv(size - len(data))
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


def rtmp_publish(sock, app, stream, tc_url=None):
    rtmp_handshake(sock)
    if tc_url is None:
        tc_url = f"rtmp://{HOST}:1935/{app}"
    connect_body = (
        amf0_str("connect")
        + amf0_num(1)
        + amf0_obj([("app", amf0_str(app)), ("tcUrl", amf0_str(tc_url))])
    )
    sock.sendall(rtmp_chunk(3, 20, 0, connect_body))
    sock.settimeout(2)
    reply = sock.recv(4096)
    if b"NetConnection.Connect.Success" not in reply:
        raise AssertionError(f"missing Connect.Success in {reply!r}")

    cs_body = amf0_str("createStream") + amf0_num(2) + amf0_null()
    sock.sendall(rtmp_chunk(3, 20, 0, cs_body))
    reply = sock.recv(4096)
    if b"_result" not in reply:
        raise AssertionError(f"missing createStream _result in {reply!r}")

    pub_body = (
        amf0_str("publish")
        + amf0_num(3)
        + amf0_null()
        + amf0_str(stream)
        + amf0_str("live")
    )
    sock.sendall(rtmp_chunk(8, 20, 1, pub_body))
    return sock.recv(4096)


def make_avc_seq_header():
    sps = b"\x67\x64\x00\x1f"
    pps = b"\x68\xeb\xe3"
    return (
        b"\x17\x00\x00\x00\x00\x01\x64\x00\x1f\xff\xe1"
        + struct.pack(">H", len(sps)) + sps
        + b"\x01" + struct.pack(">H", len(pps)) + pps
    )


def make_avc_idr(fill_size=64):
    nalu = b"\x65" + b"\x42" * fill_size
    return b"\x17\x01\x00\x00\x00" + struct.pack(">I", len(nalu)) + nalu


def make_avc_pframe(fill_size=256):
    nalu = b"\x41" + b"\x55" * fill_size
    return b"\x27\x01\x00\x00\x00" + struct.pack(">I", len(nalu)) + nalu


def make_aac_seq_header():
    return b"\xaf\x00\x11\x90"


def http_get_raw(addr, path, rcvbuf=None):
    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    if rcvbuf is not None:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, rcvbuf)
    sock.settimeout(2)
    sock.connect(addr)
    req = f"GET {path} HTTP/1.1\r\nHost: {addr[0]}:{addr[1]}\r\nConnection: close\r\n\r\n"
    sock.sendall(req.encode("ascii"))
    return sock


class Process(unittest.TestCase):
    def fail_start(self, args, reason, **options):
        with child(SERVER, *args, **options) as proc:
            out, err = proc.communicate(timeout=5)
            self.assertGreater(proc.returncode, 0)
            self.assertNotIn(b"READY", out)
            self.assertIn(b"START_FAILED", err)
            self.assertIn(reason.encode(), err)

    def test_ac16_options_and_removed_echo(self):
        self.fail_start([], "--rtmp")
        self.fail_start(["--echo"], "--echo")
        cases = [
            ["--rtmp"], ["--unknown"], ["--port"], ["--http-port"],
            ["--port", "1", "--port", "2"], ["--http-port", "1", "--http-port", "2"],
        ]
        for key, low, high in [("--port", 0, 65535), ("--http-port", 0, 65535),
                               ("--workers", 1, 32),
                               ("--idle-timeout-ms", 1, 3600000),
                               ("--write-timeout-ms", 1, 3600000)]:
            for invalid in [str(low - 1), str(high + 1), "+1", "3x", "9" * 30, ""]:
                cases.append([key, invalid])
        for args in cases:
            with self.subTest(args=args):
                self.fail_start(["--rtmp", *args], args[0])

    def test_p0_security_option_validation(self):
        edge = ["--role", "edge", "--origin", "127.0.0.1:1935"]
        self.fail_start(edge + ["--origin-tls"], "missing --origin-ca")
        self.fail_start(edge + ["--origin-tls", "--origin-tls"], "duplicate --origin-tls")
        self.fail_start(edge + ["--origin-tls", "--origin-ca", "missing-ca.pem"],
                        "cannot read --origin-ca")
        self.fail_start(["--rtmp", "--origin-tls", "--origin-ca", "missing-ca.pem"],
                        "origin TLS options require --role edge")
        self.fail_start(edge + ["--grant-state", "grants.state"],
                        "--grant-state requires --control-port and --control-token")
        self.fail_start(edge + ["--rtc-port", "0", "--grant-state", "grants.state"],
                        "--rtc-port requires --control-port and --control-token")
        with tempfile.TemporaryDirectory(prefix="streamrelay-missing-state-") as directory:
            missing = os.path.join(directory, "missing.state")
            with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as probe:
                probe.bind((HOST, 0))
                control_port = probe.getsockname()[1]
            self.fail_start(["--rtmp", "--port", "0", "--http-port", "0",
                             "--control-port", str(control_port), "--control-token", "ctl",
                             "--grant-state", missing], "grant state file does not exist")

    def test_ac03_port_in_use(self):
        with socket.socket() as listener:
            listener.bind((HOST, 0))
            listener.listen()
            addr = listener.getsockname()
            self.fail_start(["--rtmp", "--port", str(addr[1]), "--http-port", "0"], "bind")
            self.fail_start(["--rtmp", "--port", "0", "--http-port", str(addr[1])], "bind")
            with socket.create_connection(addr, 2):
                listener.settimeout(2)
                listener.accept()[0].close()

    def test_ac04_worker_init_failure(self):
        def limit_fds():
            resource.setrlimit(resource.RLIMIT_NOFILE, (24, 24))

        with socket.socket() as reserve:
            reserve.bind((HOST, 0))
            addr = reserve.getsockname()
        self.fail_start(["--rtmp", "--workers", "32", "--port", str(addr[1]), "--http-port", "0"],
                        "worker", preexec_fn=limit_fds)
        with socket.socket() as retry:
            retry.bind(addr)

    def test_ac15_ready_and_restart(self):
        rtmp_port = "0"
        http_port = "0"
        for sig in (signal.SIGINT, signal.SIGTERM):
            with child(SERVER, "--rtmp", "--port", rtmp_port, "--http-port", http_port,
                       "--workers", "2") as proc:
                rtmp_addr, http_addr = ready(proc)
                if rtmp_port != "0":
                    self.assertEqual(rtmp_port, str(rtmp_addr[1]))
                    self.assertEqual(http_port, str(http_addr[1]))
                rtmp_port = str(rtmp_addr[1])
                http_port = str(http_addr[1])
                with socket.create_connection(rtmp_addr, 2) as sock:
                    rtmp_handshake(sock)
                with http_get_raw(http_addr, "/live/missing.flv") as hsock:
                    hsock.settimeout(2)
                    resp = hsock.recv(4096)
                    self.assertIn(b"404 Not Found", resp)
                proc.send_signal(sig)
                out, err = proc.communicate(timeout=5)
                self.assertEqual(proc.returncode, 0, err)
                self.assertNotIn(b"READY", out)

    def test_ac11_ac12_publish_conflict_republish_and_shutdown(self):
        with child(SERVER, "--rtmp", "--port", "0", "--http-port", "0", "--workers", "2") as proc:
            addr, _ = ready(proc)
            with socket.create_connection(addr, 2) as pub_a:
                reply_a = rtmp_publish(pub_a, "live", "room1?token=secret")
                self.assertIn(b"NetStream.Publish.Start", reply_a)
                expect_event(proc, b"RTMP_PUBLISH_START key=__defaultVhost__/live/room1 gen=1")

                with socket.create_connection(addr, 2) as pub_b:
                    reply_b = rtmp_publish(pub_b, "live", "room1.flv")
                    self.assertIn(b"NetStream.Publish.BadName", reply_b)
                    expect_event(proc, b"RTMP_REJECT duplicate_publisher")

                pub_a.sendall(rtmp_chunk(4, 8, 1, b"audio_payload", ts=100))
                pub_a.sendall(rtmp_chunk(6, 9, 1, b"V" * 300, ts=140))

            expect_event(proc, b"RTMP_PUBLISH_STOP key=__defaultVhost__/live/room1 gen=1")
            with socket.create_connection(addr, 2) as pub_c:
                reply_c = rtmp_publish(pub_c, "live", "room1")
                self.assertIn(b"NetStream.Publish.Start", reply_c)
                expect_event(proc, b"RTMP_PUBLISH_START key=__defaultVhost__/live/room1 gen=2")
                proc.terminate()
                out, err = proc.communicate(timeout=4)
                self.assertEqual(proc.returncode, 0, err)
                self.assertIn(b"DRAINING", err)

    def test_ac05_ac07_ac09_http_flv_playback_and_slow_reader_isolation(self):
        with child(SERVER, "--rtmp", "--port", "0", "--http-port", "0",
                   "--workers", "2", "--write-timeout-ms", "400") as proc:
            rtmp_addr, http_addr = ready(proc)
            with socket.create_connection(rtmp_addr, 2) as pub:
                reply = rtmp_publish(pub, "live", "demo?token=secret")
                self.assertIn(b"NetStream.Publish.Start", reply)
                expect_event(proc, b"RTMP_PUBLISH_START key=__defaultVhost__/live/demo gen=1")

                metadata = (amf0_str("@setDataFrame") + amf0_str("onMetaData")
                            + amf0_obj([("width", amf0_num(1280))]))
                pub.sendall(rtmp_chunk(5, 18, 1, metadata, ts=0))
                pub.sendall(rtmp_chunk(6, 9, 1, make_avc_seq_header(), ts=0))
                pub.sendall(rtmp_chunk(4, 8, 1, make_aac_seq_header(), ts=0))
                pub.sendall(rtmp_chunk(6, 9, 1, make_avc_idr(128), ts=40))
                time.sleep(0.05)

                healthy = http_get_raw(http_addr, "/live/demo.flv?token=viewer1")
                healthy.setblocking(False)
                slow = http_get_raw(http_addr, "/live/demo.flv?token=slow", rcvbuf=4096)
                slow.settimeout(2)

                try:
                    received = bytearray()
                    for i in range(1, 100):
                        frame = make_avc_pframe(32768)
                        pub.sendall(rtmp_chunk(6, 9, 1, frame, ts=40 + i * 33))
                        while True:
                            try:
                                chunk = healthy.recv(65536)
                                if not chunk:
                                    break
                                received.extend(chunk)
                            except BlockingIOError:
                                break
                        time.sleep(0.01)

                    healthy.settimeout(0.5)
                    while True:
                        try:
                            chunk = healthy.recv(65536)
                            if not chunk:
                                break
                            received.extend(chunk)
                        except socket.timeout:
                            break
                    self.assertIn(b"HTTP/1.1 200 OK\r\n", received)
                    self.assertIn(b"Content-Type: video/x-flv\r\n", received)
                    self.assertIn(b"FLV\x01\x05\x00\x00\x00\x09", received)
                    # M1.5 AC-01: the first Script Tag payload starts at onMetaData.
                    script_at = received.index(b"\x02\x00\x0aonMetaData")
                    self.assertEqual(received[script_at - 11], 0x12)
                    self.assertNotIn(b"@setDataFrame", received)

                    expect_event(proc, b"CLOSE ")
                finally:
                    healthy.close()
                    slow.close()

            expect_event(proc, b"RTMP_PUBLISH_STOP key=__defaultVhost__/live/demo gen=1")
            proc.terminate()
            out, err = proc.communicate(timeout=4)
            self.assertEqual(proc.returncode, 0, err)

    def test_ac_vlc_05_paused_publisher_sends_current_idr_without_waiting(self):
        with child(SERVER, "--rtmp", "--port", "0", "--http-port", "0",
                   "--workers", "2") as proc:
            rtmp_addr, http_addr = ready(proc)
            with socket.create_connection(rtmp_addr, 2) as pub:
                reply = rtmp_publish(pub, "live", "paused")
                self.assertIn(b"NetStream.Publish.Start", reply)
                expect_event(proc, b"RTMP_PUBLISH_START key=__defaultVhost__/live/paused gen=1")
                vcfg = make_avc_seq_header()
                acfg = make_aac_seq_header()
                idr = make_avc_idr(64)
                pub.sendall(rtmp_chunk(6, 9, 1, vcfg, ts=0))
                pub.sendall(rtmp_chunk(4, 8, 1, acfg, ts=0))
                pub.sendall(rtmp_chunk(6, 9, 1, idr, ts=40))

                viewer = http_get_raw(http_addr, "/live/paused.flv")
                try:
                    viewer.settimeout(2)
                    received = bytearray()
                    deadline = time.monotonic() + 2
                    while b"FLV\x01\x05" not in received and time.monotonic() < deadline:
                        received.extend(viewer.recv(65536))
                    self.assertIn(b"HTTP/1.1 200 OK\r\n", received)
                    self.assertIn(b"FLV\x01\x05\x00\x00\x00\x09", received)
                    self.assertEqual(received.count(idr), 1)
                    self.assertNotIn(b"504 Gateway Timeout", received)
                finally:
                    viewer.close()

    def test_m21_slow_reader_recovery_and_hard_disconnect(self):
        def verify_chunked_flv_stream(raw_bytes):
            sep = raw_bytes.index(b"\r\n\r\n")
            headers = raw_bytes[:sep]
            self.assertIn(b"HTTP/1.1 200 OK", headers)
            body = raw_bytes[sep + 4:]
            flv = bytearray()
            pos = 0
            while pos < len(body):
                crlf = body.find(b"\r\n", pos)
                if crlf < 0:
                    break
                chunk_len = int(body[pos:crlf], 16)
                pos = crlf + 2
                if chunk_len == 0:
                    break
                if pos + chunk_len + 2 > len(body):
                    break
                flv.extend(body[pos:pos + chunk_len])
                self.assertEqual(body[pos + chunk_len:pos + chunk_len + 2], b"\r\n")
                pos += chunk_len + 2
            self.assertGreaterEqual(len(flv), 13)
            self.assertEqual(flv[:9], b"FLV\x01\x05\x00\x00\x00\x09")
            self.assertEqual(flv[9:13], b"\x00\x00\x00\x00")
            tag_pos = 13
            tag_count = 0
            max_ts = 0
            while tag_pos + 15 <= len(flv):
                data_size = int.from_bytes(flv[tag_pos + 1:tag_pos + 4], "big")
                if tag_pos + 11 + data_size + 4 > len(flv):
                    break
                ts_low = int.from_bytes(flv[tag_pos + 4:tag_pos + 7], "big")
                ts_ext = flv[tag_pos + 7]
                ts_ms = (ts_ext << 24) | ts_low
                max_ts = max(max_ts, ts_ms)
                prev_size = int.from_bytes(
                    flv[tag_pos + 11 + data_size:tag_pos + 15 + data_size], "big")
                self.assertEqual(prev_size, 11 + data_size)
                tag_pos += 11 + data_size + 4
                tag_count += 1
            self.assertEqual(tag_pos, len(flv), "truncated FLV tag boundary detected")
            return tag_count, max_ts

        with child(SERVER, "--rtmp", "--port", "0", "--http-port", "0",
                   "--workers", "2", "--write-timeout-ms", "1200") as proc:
            rtmp_addr, http_addr = ready(proc)
            with socket.create_connection(rtmp_addr, 2) as pub:
                reply = rtmp_publish(pub, "live", "recover")
                self.assertIn(b"NetStream.Publish.Start", reply)
                expect_event(proc, b"RTMP_PUBLISH_START key=__defaultVhost__/live/recover gen=1")

                pub.sendall(rtmp_chunk(6, 9, 1, make_avc_seq_header(), ts=0))
                pub.sendall(rtmp_chunk(4, 8, 1, make_aac_seq_header(), ts=0))
                pub.sendall(rtmp_chunk(6, 9, 1, make_avc_idr(256), ts=40))
                time.sleep(0.05)

                healthy = http_get_raw(http_addr, "/live/recover.flv")
                healthy.setblocking(False)
                recoverable = http_get_raw(http_addr, "/live/recover.flv", rcvbuf=8192)
                recoverable.setblocking(False)
                dead_slow = http_get_raw(http_addr, "/live/recover.flv", rcvbuf=4096)
                dead_slow.settimeout(2)

                try:
                    healthy_buf = bytearray()
                    recover_buf = bytearray()

                    def drain(sock, buf):
                        while True:
                            try:
                                data = sock.recv(65536)
                                if not data:
                                    return False
                                buf.extend(data)
                            except BlockingIOError:
                                return True

                    # Phase 1: push burst while `recoverable` pauses reading to build backlog.
                    for i in range(1, 35):
                        pub.sendall(rtmp_chunk(6, 9, 1, make_avc_pframe(24576), ts=40 + i * 33))
                        drain(healthy, healthy_buf)
                        time.sleep(0.01)

                    # Phase 2: `recoverable` resumes reading; publisher emits a new IDR + P-frames.
                    drain(recoverable, recover_buf)
                    pub.sendall(rtmp_chunk(6, 9, 1, make_avc_idr(2048), ts=2000))
                    for i in range(1, 20):
                        pub.sendall(rtmp_chunk(6, 9, 1, make_avc_pframe(8192), ts=2000 + i * 33))
                        drain(healthy, healthy_buf)
                        drain(recoverable, recover_buf)
                        time.sleep(0.01)

                    # Drain remaining chunks briefly.
                    for _ in range(30):
                        drain(healthy, healthy_buf)
                        drain(recoverable, recover_buf)
                        time.sleep(0.02)

                    h_tags, h_max_ts = verify_chunked_flv_stream(bytes(healthy_buf))
                    r_tags, r_max_ts = verify_chunked_flv_stream(bytes(recover_buf))
                    self.assertGreaterEqual(h_tags, 20)
                    self.assertGreaterEqual(r_tags, 5)
                    self.assertGreaterEqual(h_max_ts, 2000)
                    self.assertGreaterEqual(r_max_ts, 2000)

                    # `dead_slow` never reads and must be disconnected cleanly.
                    expect_event(proc, b"CLOSE ")
                finally:
                    healthy.close()
                    recoverable.close()
                    dead_slow.close()

            expect_event(proc, b"RTMP_PUBLISH_STOP key=__defaultVhost__/live/recover gen=1")
            proc.terminate()
            out, err = proc.communicate(timeout=4)
            self.assertEqual(proc.returncode, 0, err)

    def test_m22_dual_flv_hls_and_republish(self):
        def http_get_complete(addr, path):
            with socket.create_connection(addr, 2) as sock:
                req = f"GET {path} HTTP/1.1\r\nHost: {addr[0]}:{addr[1]}\r\nConnection: close\r\n\r\n"
                sock.sendall(req.encode("ascii"))
                sock.settimeout(3)
                buf = bytearray()
                while True:
                    chunk = sock.recv(65536)
                    if not chunk:
                        break
                    buf.extend(chunk)
            sep = buf.index(b"\r\n\r\n")
            return bytes(buf[:sep]), bytes(buf[sep + 4:])

        def mpeg2_crc32(data):
            crc = 0xFFFFFFFF
            for b in data:
                crc ^= b << 24
                for _ in range(8):
                    if crc & 0x80000000:
                        crc = ((crc << 1) ^ 0x04C11DB7) & 0xFFFFFFFF
                    else:
                        crc = (crc << 1) & 0xFFFFFFFF
            return crc

        def verify_ts_segment(ts_bytes):
            self.assertGreater(len(ts_bytes), 0)
            self.assertEqual(len(ts_bytes) % 188, 0)
            pat_ok = False
            pmt_ok = False
            for off in range(0, len(ts_bytes), 188):
                pkt = ts_bytes[off:off + 188]
                self.assertEqual(pkt[0], 0x47)
                pid = ((pkt[1] & 0x1F) << 8) | pkt[2]
                pusi = (pkt[1] & 0x40) != 0
                if pusi and pid in (0x0000, 0x1000):
                    pointer = pkt[4]
                    sec_start = 5 + pointer
                    sec_len = ((pkt[sec_start + 1] & 0x0F) << 8) | pkt[sec_start + 2]
                    sec = pkt[sec_start:sec_start + 3 + sec_len]
                    self.assertEqual(mpeg2_crc32(sec), 0)
                    if pid == 0x0000:
                        pat_ok = True
                    else:
                        pmt_ok = True
            self.assertTrue(pat_ok and pmt_ok)

        with child(SERVER, "--rtmp", "--port", "0", "--http-port", "0", "--workers", "2") as proc:
            rtmp_addr, http_addr = ready(proc)

            # Generation 1: publish 2 GOPs (0ms -> 2000ms -> 4000ms) while FLV viewer is connected.
            with socket.create_connection(rtmp_addr, 2) as pub1:
                self.assertIn(b"NetStream.Publish.Start", rtmp_publish(pub1, "live", "dual"))
                expect_event(proc, b"RTMP_PUBLISH_START key=__defaultVhost__/live/dual gen=1")

                pub1.sendall(rtmp_chunk(6, 9, 1, make_avc_seq_header(), ts=0))
                pub1.sendall(rtmp_chunk(4, 8, 1, make_aac_seq_header(), ts=0))
                pub1.sendall(rtmp_chunk(6, 9, 1, make_avc_idr(512), ts=0))
                time.sleep(0.05)

                flv1 = http_get_raw(http_addr, "/live/dual.flv")
                flv1.settimeout(2)
                try:
                    pub1.sendall(rtmp_chunk(6, 9, 1, make_avc_pframe(512), ts=1000))
                    pub1.sendall(rtmp_chunk(6, 9, 1, make_avc_idr(512), ts=2000))
                    pub1.sendall(rtmp_chunk(6, 9, 1, make_avc_pframe(512), ts=3000))
                    pub1.sendall(rtmp_chunk(6, 9, 1, make_avc_idr(512), ts=4000))
                    time.sleep(0.08)

                    flv_data = flv1.recv(65536)
                    self.assertIn(b"HTTP/1.1 200 OK\r\n", flv_data)
                    self.assertIn(b"FLV\x01\x05\x00\x00\x00\x09", flv_data)

                    hdr, m3u8 = http_get_complete(http_addr, "/live/dual.m3u8")
                    self.assertIn(b"HTTP/1.1 200 OK", hdr)
                    self.assertIn(b"application/vnd.apple.mpegurl", hdr)
                    self.assertIn(b"dual/1.ts", m3u8)

                    ts_hdr, ts_body = http_get_complete(http_addr, "/live/dual/1.ts")
                    self.assertIn(b"HTTP/1.1 200 OK", ts_hdr)
                    self.assertIn(b"video/mp2t", ts_hdr)
                    verify_ts_segment(ts_body)
                finally:
                    flv1.close()

            expect_event(proc, b"RTMP_PUBLISH_STOP key=__defaultVhost__/live/dual gen=1")

            # Generation 2: republish same stream key and verify both FLV reconnect and HLS discontinuity.
            with socket.create_connection(rtmp_addr, 2) as pub2:
                self.assertIn(b"NetStream.Publish.Start", rtmp_publish(pub2, "live", "dual"))
                expect_event(proc, b"RTMP_PUBLISH_START key=__defaultVhost__/live/dual gen=2")

                pub2.sendall(rtmp_chunk(6, 9, 1, make_avc_seq_header(), ts=0))
                pub2.sendall(rtmp_chunk(4, 8, 1, make_aac_seq_header(), ts=0))
                pub2.sendall(rtmp_chunk(6, 9, 1, make_avc_idr(512), ts=0))
                pub2.sendall(rtmp_chunk(6, 9, 1, make_avc_idr(512), ts=2000))
                time.sleep(0.08)

                flv2 = http_get_raw(http_addr, "/live/dual.flv")
                flv2.settimeout(2)
                try:
                    flv2_data = flv2.recv(65536)
                    self.assertIn(b"HTTP/1.1 200 OK\r\n", flv2_data)
                    self.assertIn(b"FLV\x01\x05\x00\x00\x00\x09", flv2_data)
                finally:
                    flv2.close()

                hdr2, m3u8_2 = http_get_complete(http_addr, "/live/dual/index.m3u8")
                self.assertIn(b"HTTP/1.1 200 OK", hdr2)
                self.assertIn(b"#EXT-X-DISCONTINUITY", m3u8_2)

            expect_event(proc, b"RTMP_PUBLISH_STOP key=__defaultVhost__/live/dual gen=2")
            proc.terminate()
            out, err = proc.communicate(timeout=4)
            self.assertEqual(proc.returncode, 0, err)

    def test_m31_origin_edge_relay_and_grace(self):
        def ready_edge(process):
            with selectors.DefaultSelector() as events:
                events.register(process.stdout, selectors.EVENT_READ)
                if not events.select(timeout=5):
                    raise TimeoutError("no edge startup result")
            line = process.stdout.readline()
            pattern = (b"READY http://" + HOST.replace(".", r"\.").encode() + rb":(\d+)\n")
            match = re.fullmatch(pattern, line)
            if not match or int(match[1]) == 0:
                raise AssertionError(f"unexpected edge startup line {line!r}")
            return (HOST, int(match[1]))

        def http_get_complete(addr, path):
            with socket.create_connection(addr, 2) as sock:
                req = f"GET {path} HTTP/1.1\r\nHost: {addr[0]}:{addr[1]}\r\nConnection: close\r\n\r\n"
                sock.sendall(req.encode("ascii"))
                sock.settimeout(3)
                buf = bytearray()
                while True:
                    chunk = sock.recv(65536)
                    if not chunk:
                        break
                    buf.extend(chunk)
            sep = buf.index(b"\r\n\r\n")
            return bytes(buf[:sep]), bytes(buf[sep + 4:])

        # AC-09: Fail-fast CLI validation for Edge mode.
        bad_missing_origin = subprocess.run(
            [SERVER, "--role", "edge", "--http-port", "0"],
            capture_output=True, timeout=5, check=False)
        self.assertNotEqual(bad_missing_origin.returncode, 0)
        self.assertIn(b"START_FAILED", bad_missing_origin.stderr)

        bad_conflict = subprocess.run(
            [SERVER, "--rtmp", "--role", "edge", "--origin", "127.0.0.1:8080"],
            capture_output=True, timeout=5, check=False)
        self.assertNotEqual(bad_conflict.returncode, 0)
        self.assertIn(b"START_FAILED", bad_conflict.stderr)

        # AC-10: Origin + Edge dual-process concurrent FLV + HLS relay, grace re-entry & expiry.
        with child(SERVER, "--rtmp", "--port", "0", "--http-port", "0", "--workers", "2") as origin:
            origin_rtmp, origin_http = ready(origin)
            origin_spec = f"{origin_http[0]}:{origin_http[1]}"

            with child(SERVER, "--role", "edge", "--origin", origin_spec,
                       "--http-port", "0", "--origin-grace-ms", "400", "--workers", "2") as edge:
                edge_http = ready_edge(edge)

                # 1) FLV concurrent subscribers + grace re-entry + grace expiry on /live/edge_demo
                with socket.create_connection(origin_rtmp, 2) as pub:
                    self.assertIn(b"NetStream.Publish.Start", rtmp_publish(pub, "live", "edge_demo"))
                    expect_event(origin, b"RTMP_PUBLISH_START key=__defaultVhost__/live/edge_demo gen=1")

                    pub.sendall(rtmp_chunk(6, 9, 1, make_avc_seq_header(), ts=0))
                    pub.sendall(rtmp_chunk(4, 8, 1, make_aac_seq_header(), ts=0))
                    pub.sendall(rtmp_chunk(6, 9, 1, make_avc_idr(512), ts=0))
                    time.sleep(0.05)

                    v1 = http_get_raw(edge_http, "/live/edge_demo.flv")
                    v2 = http_get_raw(edge_http, "/live/edge_demo.flv")
                    v1.settimeout(3)
                    v2.settimeout(3)
                    try:
                        pub.sendall(rtmp_chunk(6, 9, 1, make_avc_pframe(256), ts=100))
                        d1 = v1.recv(65536)
                        d2 = v2.recv(65536)
                        self.assertIn(b"HTTP/1.1 200 OK\r\n", d1)
                        self.assertIn(b"FLV\x01\x05\x00\x00\x00\x09", d1)
                        self.assertIn(b"HTTP/1.1 200 OK\r\n", d2)
                        self.assertIn(b"FLV\x01\x05\x00\x00\x00\x09", d2)
                    finally:
                        v1.close()
                        v2.close()

                    # Re-enter within 400ms grace period -> reuses upstream cleanly.
                    time.sleep(0.15)
                    v3 = http_get_raw(edge_http, "/live/edge_demo.flv")
                    v3.settimeout(3)
                    try:
                        pub.sendall(rtmp_chunk(6, 9, 1, make_avc_idr(512), ts=500))
                        d3 = v3.recv(65536)
                        self.assertIn(b"HTTP/1.1 200 OK\r\n", d3)
                        self.assertIn(b"FLV\x01\x05\x00\x00\x00\x09", d3)
                    finally:
                        v3.close()

                    # After grace period expires (> 400ms), Edge closes upstream pull to Origin.
                    expect_event(edge, b"EDGE_RELAY_START key=__defaultVhost__/live/edge_demo gen=1")
                    expect_event(edge, b"EDGE_RELAY_STOP key=__defaultVhost__/live/edge_demo gen=1 reason=grace_expired")

                # 2) HLS on-demand pull through Edge on /live/edge_hls
                with socket.create_connection(origin_rtmp, 2) as pub_hls:
                    self.assertIn(b"NetStream.Publish.Start", rtmp_publish(pub_hls, "live", "edge_hls"))
                    expect_event(origin, b"RTMP_PUBLISH_START key=__defaultVhost__/live/edge_hls gen=2")

                    pub_hls.sendall(rtmp_chunk(6, 9, 1, make_avc_seq_header(), ts=0))
                    pub_hls.sendall(rtmp_chunk(4, 8, 1, make_aac_seq_header(), ts=0))
                    pub_hls.sendall(rtmp_chunk(6, 9, 1, make_avc_idr(512), ts=0))
                    time.sleep(0.05)

                    # First HLS request triggers on-demand pull on Edge (503 warming up or 200).
                    hdr0, _ = http_get_complete(edge_http, "/live/edge_hls.m3u8")
                    self.assertTrue(b"503 Service Unavailable" in hdr0 or b"200 OK" in hdr0)
                    time.sleep(0.1)

                    pub_hls.sendall(rtmp_chunk(6, 9, 1, make_avc_pframe(256), ts=1000))
                    pub_hls.sendall(rtmp_chunk(6, 9, 1, make_avc_idr(512), ts=2000))
                    pub_hls.sendall(rtmp_chunk(6, 9, 1, make_avc_pframe(256), ts=3000))
                    pub_hls.sendall(rtmp_chunk(6, 9, 1, make_avc_idr(512), ts=4000))

                    m3u8 = b""
                    for _ in range(20):
                        time.sleep(0.05)
                        hdr, body = http_get_complete(edge_http, "/live/edge_hls.m3u8")
                        if b"200 OK" in hdr and b"edge_hls/1.ts" in body:
                            m3u8 = body
                            break
                    self.assertIn(b"edge_hls/1.ts", m3u8)

                    ts_hdr, ts_body = http_get_complete(edge_http, "/live/edge_hls/1.ts")
                    self.assertIn(b"HTTP/1.1 200 OK", ts_hdr)
                    self.assertIn(b"video/mp2t", ts_hdr)
                    self.assertGreater(len(ts_body), 0)
                    self.assertEqual(len(ts_body) % 188, 0)
                    self.assertEqual(ts_body[0], 0x47)

                edge.terminate()
                _, edge_err = edge.communicate(timeout=4)
                self.assertEqual(edge.returncode, 0, edge_err)

            origin.terminate()
            _, origin_err = origin.communicate(timeout=4)
            self.assertEqual(origin.returncode, 0, origin_err)


if __name__ == "__main__":
    unittest.main()
