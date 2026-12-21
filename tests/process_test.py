"""StreamRelay black-box RTMP process tests. Only the server executable is passed in."""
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
    match = re.fullmatch(rb"READY rtmp://127\.0\.0\.1:(\d+)\n", line)
    if not match or int(match[1]) == 0:
        raise AssertionError(f"unexpected startup line {line!r}")
    return HOST, int(match[1])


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
        deadline = time.monotonic() + 3
        while selector.select(max(0, deadline - time.monotonic())):
            line = proc.stderr.readline()
            if not line:
                break
            if event in line:
                return line
        raise AssertionError(f"missing event {event!r}")


# Minimal independent AMF0 + RTMP chunk helpers for black-box testing.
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
    out.append(csid & 0x3F)  # fmt=0
    out += struct.pack(">I", ts)[1:]
    out += struct.pack(">I", len(payload))[1:]
    out.append(msg_type)
    out += struct.pack("<I", stream_id)
    pos = 0
    while pos < len(payload):
        if pos > 0:
            out.append(0xC0 | (csid & 0x3F))  # fmt=3
        take = min(chunk_size, len(payload) - pos)
        out += payload[pos:pos + take]
        pos += take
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
        tc_url = f"rtmp://127.0.0.1:1935/{app}"
    connect_body = (
        amf0_str("connect")
        + amf0_num(1)
        + amf0_obj([("app", amf0_str(app)), ("tcUrl", amf0_str(tc_url))])
    )
    sock.sendall(rtmp_chunk(3, 20, 0, connect_body))
    # Read connect response bytes (WindowAck + PeerBW + SetChunkSize + _result).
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
        cases = [["--rtmp"], ["--unknown"], ["--port"], ["--port", "1", "--port", "2"]]
        for key, low, high in [("--port", 0, 65535), ("--workers", 1, 32),
                               ("--idle-timeout-ms", 1, 3600000),
                               ("--write-timeout-ms", 1, 3600000)]:
            for invalid in [str(low - 1), str(high + 1), "+1", "3x", "9" * 30, ""]:
                cases.append([key, invalid])
        for args in cases:
            with self.subTest(args=args):
                self.fail_start(["--rtmp", *args], args[0])

    def test_ac03_port_in_use(self):
        with socket.socket() as listener:
            listener.bind((HOST, 0))
            listener.listen()
            addr = listener.getsockname()
            self.fail_start(["--rtmp", "--port", str(addr[1])], "bind")
            with socket.create_connection(addr, 2):
                listener.settimeout(2)
                listener.accept()[0].close()

    def test_ac04_worker_init_failure(self):
        def limit_fds():
            resource.setrlimit(resource.RLIMIT_NOFILE, (24, 24))

        with socket.socket() as reserve:
            reserve.bind((HOST, 0))
            addr = reserve.getsockname()
        self.fail_start(["--rtmp", "--workers", "32", "--port", str(addr[1])],
                        "worker", preexec_fn=limit_fds)
        with socket.socket() as retry:
            retry.bind(addr)

    def test_ac15_ready_and_restart(self):
        port = "0"
        for sig in (signal.SIGINT, signal.SIGTERM):
            with child(SERVER, "--rtmp", "--port", port, "--workers", "2") as proc:
                addr = ready(proc)
                if port != "0":
                    self.assertEqual(port, str(addr[1]))
                port = str(addr[1])
                with socket.create_connection(addr, 2) as sock:
                    rtmp_handshake(sock)
                proc.send_signal(sig)
                out, err = proc.communicate(timeout=5)
                self.assertEqual(proc.returncode, 0, err)
                self.assertNotIn(b"READY", out)

    def test_ac11_ac12_publish_conflict_republish_and_shutdown(self):
        with child(SERVER, "--rtmp", "--port", "0", "--workers", "2") as proc:
            addr = ready(proc)
            # Publisher A succeeds.
            with socket.create_connection(addr, 2) as pub_a:
                reply_a = rtmp_publish(pub_a, "live", "room1?token=secret")
                self.assertIn(b"NetStream.Publish.Start", reply_a)
                expect_event(proc, b"RTMP_PUBLISH_START key=__defaultVhost__/live/room1 gen=1")

                # Publisher B with equivalent normalized key is rejected.
                with socket.create_connection(addr, 2) as pub_b:
                    reply_b = rtmp_publish(pub_b, "live", "room1.flv")
                    self.assertIn(b"NetStream.Publish.BadName", reply_b)
                    expect_event(proc, b"RTMP_REJECT duplicate_publisher")

                # Publisher A continues sending media cleanly.
                pub_a.sendall(rtmp_chunk(4, 8, 1, b"audio_payload", ts=100))
                pub_a.sendall(rtmp_chunk(6, 9, 1, b"V" * 300, ts=140))

            # After A disconnects, key is released and Publisher C can republish with gen=2.
            expect_event(proc, b"RTMP_PUBLISH_STOP key=__defaultVhost__/live/room1 gen=1")
            with socket.create_connection(addr, 2) as pub_c:
                reply_c = rtmp_publish(pub_c, "live", "room1")
                self.assertIn(b"NetStream.Publish.Start", reply_c)
                expect_event(proc, b"RTMP_PUBLISH_START key=__defaultVhost__/live/room1 gen=2")
                # Graceful shutdown while publishing.
                proc.terminate()
                out, err = proc.communicate(timeout=4)
                self.assertEqual(proc.returncode, 0, err)
                self.assertIn(b"DRAINING", err)


if __name__ == "__main__":
    unittest.main()
