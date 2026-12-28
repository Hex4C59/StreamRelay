"""StreamRelay black-box RTP/SFU process tests."""
import contextlib
import json
import re
import selectors
import socket
import subprocess
import sys
import time
import unittest
import urllib.error
import urllib.parse
import urllib.request

SERVER = sys.argv.pop(1)
HOST = "127.0.0.1"
SECRET = "rtc-ctl-secret"
TOKENS = (
    "rtc-pub-token-9f8a7b6c5d4e3f2a1b0c9d8e7f6a5b4c",
    "rtc-lis-token-0a1b2c3d4e5f60718293a4b5c6d7e8f9",
    "rtc-wrong-purpose-1a2b3c4d5e6f708192a3b4c5d6e7f",
    "rtc-wrong-key-2b3c4d5e6f708192a3b4c5d6e7f8091a",
    "rtc-forged-token-3c4d5e6f708192a3b4c5d6e7f8091a2",
)
ALL_SECRETS = TOKENS + (SECRET,)


@contextlib.contextmanager
def child(*argv):
    with subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          bufsize=0) as process:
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
    match = re.fullmatch(
        rb"READY rtmp://127\.0\.0\.1:(\d+) http://127\.0\.0\.1:(\d+) rtc\.udp://127\.0\.0\.1:(\d+)\n",
        line)
    if not match:
        raise AssertionError(f"unexpected startup line {line!r}")
    return int(match[1]), int(match[2]), int(match[3])


def control(port, method, path, form=None, secret=SECRET):
    data = urllib.parse.urlencode(form).encode() if form is not None else None
    req = urllib.request.Request(f"http://{HOST}:{port}{path}", data=data, method=method,
                                 headers={"X-Control-Token": secret})
    # These fixtures address only the child on loopback. Never send test
    # credentials through a proxy inherited from the development shell.
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    try:
        with opener.open(req, timeout=3) as resp:
            return resp.status, json.loads(resp.read().decode())
    except urllib.error.HTTPError as err:
        return err.code, json.loads(err.read().decode())


def register(control_port, token, stream_key, purpose, expires_at_ms, scope=None):
    return control(control_port, "POST", "/control/v1/grants", {
        "token": token,
        "stream_key": stream_key,
        "purpose": purpose,
        "expires_at_ms": str(expires_at_ms),
        **({"scope": scope} if scope is not None else {}),
    })


def rtp_packet(payload_type=96, timestamp=1000, seq=1):
    return bytes([0x80, payload_type, (seq >> 8) & 0xFF, seq & 0xFF,
                  (timestamp >> 24) & 0xFF, (timestamp >> 16) & 0xFF,
                  (timestamp >> 8) & 0xFF, timestamp & 0xFF,
                  0xDE, 0xAD, 0xBE, 0xEF, 1, 2, 3, 4])


def open_peer(rtc_port):
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind((HOST, 0))
    sock.settimeout(1.0)
    sock.connect((HOST, rtc_port))
    return sock


def hello(sock, stream_key, token, role):
    sock.sendall(f"HELLO {stream_key} {token} {role}\n".encode())
    return sock.recv(256)


def recv_rtp(sock, timeout=1.0):
    sock.settimeout(timeout)
    return sock.recv(2048)


def recv_status(sock, timeout=1.0):
    deadline = time.monotonic() + timeout
    while True:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise socket.timeout("no status reply")
        sock.settimeout(remaining)
        data = sock.recv(256)
        if data == b"KEEPALIVE\n":
            continue
        return data


def hello_ok(sock, stream_key, token, role):
    sock.sendall(f"HELLO {stream_key} {token} {role}\n".encode())
    return recv_status(sock, 1.0)


def rtc_state(control_port, stream_key):
    status, state = control(
        control_port, "GET", "/control/v1/rtc/sessions?stream_key=" + urllib.parse.quote(stream_key))
    if status != 200:
        raise AssertionError(f"unexpected rtc state status {status}")
    return state


def wait_until(predicate, timeout=3.0, interval=0.05):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if predicate():
            return True
        time.sleep(interval)
    return predicate()


class RtcProcessTest(unittest.TestCase):
    def test_four_streams_shared_ssrc_ac3(self):
        with socket.socket() as probe:
            probe.bind((HOST, 0))
            port = probe.getsockname()[1]
        with child(SERVER, "--rtmp", "--port", "0", "--http-port", "0",
                   "--control-port", str(port), "--control-token", SECRET, "--rtc-port", "0") as proc, \
                contextlib.ExitStack() as stack:
            _, _, udp = ready(proc)
            keys = ["__defaultVhost__/rtc/flow" + str(i) for i in range(4)]
            peers, credentials = {}, {}
            expiry = int(time.time() * 1000) + 60000
            for i, key in enumerate(keys):
                for j in range(4):
                    role = "publish" if i == j else "listen"
                    s = peers[i, j] = stack.enter_context(open_peer(udp))
                    value = credentials[i, j] = f"case-ac3-{i}-{j}"
                    self.assertEqual(register(port, value, key, "rtc_"+role, expiry, "four")[0], 200)
                    self.assertEqual(hello_ok(s, key, value, role), b"HELLO_OK\n")
                    if i != j:
                        self.assertEqual(hello_ok(s, keys[j], value, role), b"HELLO_DENIED\n")
            self.assertEqual(len({p.getsockname() for p in peers.values()}), 16)
            generations = set()
            # Same SSRC across all streams, independently marked payloads.
            for i, key in enumerate(keys):
                state = rtc_state(port, key)
                self.assertEqual((state["publishers"], state["subscribers"]), (1, 3))
                generations.add(state["generation"])
                video = rtp_packet(96 | 128, 3000, 300+i) + bytes([i])
                audio = rtp_packet(97, 1024, 500+i)[:8] + b"aud1" + bytes([i]*4)
                sr = bytes.fromhex("80 c8 00 06 deadbeef 01020304 05060708 00015f90 00000001 00000004")
                for packet in (video, audio, sr[:-1]+bytes([i+5])):
                    peers[i, i].send(packet)
                    for j in range(4):
                        if i != j:
                            self.assertEqual(recv_status(peers[i, j]), packet)
            self.assertEqual(len(generations), 4)
            for i in range(4):
                for delta in (1, 2, 3):
                    j = (i+delta) % 4
                    sender = bytes([1, 2, i, j])
                    rr = bytes.fromhex("81 c9 00 07") + sender + bytes.fromhex(
                        "deadbeef 08000001 00010002 00000003 03040506 00010000")
                    nack = bytes.fromhex("81 cd 00 03") + sender + bytes.fromhex("deadbeef ffff0001")
                    feedback = [rr, nack, nack[:8]+b"aud1"+nack[12:]]
                    if delta == 1:
                        feedback.append(bytes.fromhex("81 ce 00 02")+sender+bytes.fromhex("deadbeef"))
                    for packet in feedback:
                        peers[i, j].send(packet)
                        self.assertEqual(recv_status(peers[i, i]), packet)
            # No cross-stream leftovers or feedback sent to listeners.
            with selectors.DefaultSelector() as sel:
                for p in peers.values():
                    sel.register(p, selectors.EVENT_READ)
                for item, _ in sel.select(0.08):
                    self.assertEqual(item.fileobj.recv(256), b"KEEPALIVE\n")
            status, result = control(port, "POST", "/control/v1/grants/revoke", {"token": credentials[1, 2]})
            self.assertEqual((status, result["closed"]), (200, 1))
            for i, key in enumerate(keys):
                self.assertEqual(rtc_state(port, key)["subscribers"], 2 if i == 1 else 3)
                packet = rtp_packet(96, seq=340+i)
                peers[i, i].send(packet)
                for j in range(4):
                    if i != j and (i, j) != (1, 2):
                        self.assertEqual(recv_status(peers[i, j]), packet)
            with self.assertRaises(socket.timeout):
                recv_status(peers[1, 2], 0.08)
            status, result = control(port, "POST", "/control/v1/grants/revoke-group", {"scope": "four"})
            self.assertEqual((status, result["closed"], result["revoked"]), (200, 15, 15))
            for (i, j), p in peers.items():
                role = "publish" if i == j else "listen"
                self.assertEqual(hello_ok(p, keys[i], credentials[i, j], role), b"HELLO_DENIED\n")
            for key in keys:
                state = rtc_state(port, key)
                self.assertEqual((state["publishers"], state["subscribers"]), (0, 0))
            _, result = control(port, "GET", "/control/v1/grants/stats")
            self.assertEqual((result["active"], result["rtc_endpoints"], result["revoked"]), (0, 0, 16))

    def test_exact_group_recovery_ac2(self):
        with socket.socket() as probe:
            probe.bind((HOST, 0))
            port = probe.getsockname()[1]
        with child(SERVER, "--rtmp", "--port", "0", "--http-port", "0",
                   "--control-port", str(port), "--control-token", SECRET, "--rtc-port", "0") as proc:
            _, _, udp = ready(proc)
            key, other = "__defaultVhost__/rtc/p", "__defaultVhost__/rtc/q"
            expiry = int(time.time() * 1000) + 60000
            group = "audience:L1"
            revoke = "/control/v1/grants/revoke-group"
            stats = "/control/v1/grants/stats"
            for i, (stream, role, scope) in enumerate([
                (key, "rtc_publish", group), (key, "rtc_listen", group),
                (key, "watch", group), (other, "rtc_publish", group+"0"),
                (other, "rtc_listen", None)
            ]):
                self.assertEqual(register(port, TOKENS[i], stream, role, expiry, scope)[0], 200)
            with contextlib.ExitStack() as stack:
                pub, sub, safe_pub, safe_sub = [stack.enter_context(open_peer(udp)) for _ in range(4)]
                for sock, stream, index, role in [(pub, key, 0, "publish"), (sub, key, 1, "listen"),
                                                   (safe_pub, other, 3, "publish"), (safe_sub, other, 4, "listen")]:
                    self.assertEqual(hello_ok(sock, stream, TOKENS[index], role), b"HELLO_OK\n")
                self.assertEqual(control(port, "POST", revoke, {"scope": group}, "incorrect")[0], 403)
                code, summary = control(port, "GET", stats+"?scope=audience%3AL1")
                self.assertEqual(code, 200)
                self.assertEqual((summary["active"], summary["rtc_publish"], summary["rtc_listen"],
                                  summary["watch"], summary["rtc_endpoints"]), (3, 1, 1, 1, 2))
                for invalid in ("", "*", "bad scope", "x"*129, "not\x00text"):
                    self.assertEqual(control(port, "POST", revoke, {"scope": invalid})[0], 400)
                    self.assertEqual(register(port, "unused", key, "watch", expiry, invalid)[0], 400)
                self.assertEqual(control(port, "POST", revoke, {})[0], 400)
                self.assertEqual(control(port, "GET", stats+"?scope=")[0], 400)
                self.assertEqual(control(port, "POST", revoke, {"scope": group, "extra": "x"})[0], 400)
                self.assertEqual(control(port, "GET", revoke+"?scope=abc")[0], 405)
                self.assertEqual(register(port, TOKENS[0], key, "rtc_publish", expiry, group+"0")[0], 400)
                for n in (3, 0):
                    status, body = control(port, "POST", revoke, {"scope": group})
                    self.assertEqual(status, 200)
                    self.assertEqual((body["revoked"], body["closed"]), (n, 2 if n else 0))
                active = rtc_state(port, key)
                self.assertEqual((active["publishers"], active["subscribers"]), (0, 0))
                self.assertEqual(hello_ok(pub, key, TOKENS[0], "publish"), b"HELLO_DENIED\n")
                self.assertEqual(hello_ok(sub, key, TOKENS[1], "listen"), b"HELLO_DENIED\n")
                self.assertEqual(register(port, TOKENS[1], key, "rtc_listen", expiry, group)[0], 400)
                safe_pub.sendall(rtp_packet())
                self.assertEqual(recv_rtp(safe_sub), rtp_packet())
                code, summary = control(port, "GET", stats)
                self.assertEqual(code, 200)
                self.assertEqual((summary["active"], summary["revoked"], summary["rtc_endpoints"]), (2, 3, 2))
                self.assertFalse(any(s in str(summary) for s in ALL_SECRETS + (group,)))


    def test_hello_auth_fanout_revoke_and_redaction(self):
        control_port = 1988
        with child(SERVER, "--rtmp", "--http-port", "0", "--control-port", str(control_port),
                   "--control-token", SECRET, "--rtc-port", "0") as proc:
            _, _, rtc_port = ready(proc)
            key = "__defaultVhost__/rtc/L1_A1"
            expires = int(time.time() * 1000) + 60000
            self.assertEqual(register(control_port, TOKENS[0], key, "rtc_publish", expires)[0], 200)
            self.assertEqual(register(control_port, TOKENS[1], key, "rtc_listen", expires)[0], 200)
            self.assertEqual(register(control_port, TOKENS[2], key, "watch", expires)[0], 200)
            self.assertEqual(register(control_port, TOKENS[3], "__defaultVhost__/rtc/other", "rtc_listen", expires)[0], 200)
            # Access control rejects illegal RTC purposes.
            self.assertEqual(register(control_port, "bad-purpose-token", key, "rtc_admin", expires)[0], 400)

            publisher = open_peer(rtc_port)
            listener = open_peer(rtc_port)
            outsider = open_peer(rtc_port)
            try:
                packet = rtp_packet()
                # Unauthorized endpoint receives no data and no reply.
                publisher.sendall(packet)
                with self.assertRaises(socket.timeout):
                    publisher.recv(256)

                self.assertEqual(hello(publisher, key, TOKENS[2], "publish"), b"HELLO_DENIED\n")
                self.assertEqual(hello(listener, key, TOKENS[3], "listen"), b"HELLO_DENIED\n")
                self.assertEqual(hello(publisher, key, "not-a-ticket", "publish"), b"HELLO_DENIED\n")
                self.assertEqual(hello(publisher, key, TOKENS[0], "listen"), b"HELLO_DENIED\n")

                self.assertEqual(hello(publisher, key, TOKENS[0], "publish"), b"HELLO_OK\n")
                self.assertEqual(hello(listener, key, TOKENS[1], "listen"), b"HELLO_OK\n")

                status, state = control(control_port, "GET",
                                        "/control/v1/rtc/sessions?stream_key=" + urllib.parse.quote(key))
                self.assertEqual(status, 200)
                self.assertEqual(state["publishers"], 1)
                self.assertEqual(state["subscribers"], 1)
                self.assertFalse(state["receiving"])

                publisher.sendall(packet)
                self.assertEqual(recv_rtp(listener), packet)
                with self.assertRaises(socket.timeout):
                    recv_rtp(outsider, 0.2)
                status, state = control(control_port, "GET",
                                        "/control/v1/rtc/sessions?stream_key=" + urllib.parse.quote(key))
                self.assertTrue(state["receiving"])
                self.assertEqual(state["rtp_packets"], 1)
                self.assertEqual(state["generation"], 1)

                status, body = control(control_port, "POST", "/control/v1/grants/revoke",
                                       {"token": TOKENS[1]})
                self.assertEqual(status, 200)
                self.assertEqual(body["closed"], 1)
                publisher.sendall(packet)
                with self.assertRaises(socket.timeout):
                    recv_rtp(listener, 0.2)

                status, body = control(control_port, "POST", "/control/v1/grants/revoke",
                                       {"token": TOKENS[0]})
                self.assertEqual(status, 200)
                self.assertEqual(body["closed"], 1)
                publisher.sendall(packet)
                with self.assertRaises(socket.timeout):
                    recv_rtp(publisher, 0.2)
                status, state = control(control_port, "GET",
                                        "/control/v1/rtc/sessions?stream_key=" + urllib.parse.quote(key))
                self.assertEqual(state["publishers"], 0)
                self.assertEqual(state["subscribers"], 0)
            finally:
                for sock in (publisher, listener, outsider):
                    sock.close()
            proc.kill()
            proc.wait(timeout=5)
            logs = proc.stdout.read() + proc.stderr.read()
            for secret in ALL_SECRETS:
                self.assertNotIn(secret.encode(), logs)

    def test_rtcp_routing_ac14_ac15(self):
        port = 1988
        with child(SERVER, "--rtmp", "--port", "0", "--http-port", "0", "--control-port", str(port),
                   "--control-token", SECRET, "--rtc-port", "0") as proc:
            _, _, udp = ready(proc)
            key, other = "__defaultVhost__/rtc/sample", "__defaultVhost__/rtc/other"
            expires = int(time.time() * 1000) + 60000
            for i, role in enumerate(("rtc_publish", "rtc_listen") * 2):
                self.assertEqual(register(port, TOKENS[i], key if i < 2 else other, role, expires)[0], 200)
            with open_peer(udp) as p, open_peer(udp) as l, open_peer(udp) as l2, \
                    open_peer(udp) as p2, open_peer(udp) as l3, open_peer(udp) as unbound:
                for sock, stream, ix, role in ((p, key, 0, "publish"), (l, key, 1, "listen"),
                                               (l2, key, 1, "listen"), (p2, other, 2, "publish"),
                                               (l3, other, 3, "listen")):
                    self.assertEqual(hello_ok(sock, stream, TOKENS[ix], role), b"HELLO_OK\n")
                sr = bytes.fromhex("80 c8 00 06 deadbeef 01020304 05060708 00015f90 00000001 00000004")
                rr = bytes.fromhex("81 c9 00 07 00112233 deadbeef 08000001 00010002 00000003 03040506 00010000")
                nack = bytes.fromhex("81 cd 00 03 00112233 deadbeef ffff0001")
                pli = bytes.fromhex("81 ce 00 02 00112233 deadbeef")
                video = rtp_packet(96 | 128)
                audio = rtp_packet(97)[:8] + b"aud1abcd"
                p.send(sr)  # No media SSRC yet. Neither RTCP direction binds an SSRC.
                l.send(rr)
                with self.assertRaises(socket.timeout):
                    recv_status(l, 0.1)
                self.assertFalse(rtc_state(port, key)["receiving"])
                p2.send(video)
                self.assertEqual(recv_status(l3), video)
                for packet in (video, audio, sr):
                    p.send(packet)
                    for listener in (l, l2):
                        self.assertEqual(recv_status(listener), packet)
                for feedback in (rr, nack, pli, nack[:8] + b"aud1" + nack[12:]):
                    l.send(feedback)
                    self.assertEqual(recv_status(p), feedback)
                # Non-member, wrong direction, malformed and wrong-media feedback cannot leak.
                unbound.send(nack)
                l.send(sr)
                p.send(nack)
                l.send(pli[:8] + b"aud1")
                l.send(nack[:8] + b"bad!" + nack[12:])
                l.send(nack + nack)
                p.send(sr[:-1])
                for sock in (p, p2, l2, l3, unbound):
                    with self.assertRaises(socket.timeout):
                        recv_status(sock, 0.08)
                self.assertEqual(rtc_state(port, key)["rtp_packets"], 2)
                p.send(video)  # Retransmit from publisher, not from relay storage.
                for listener in (l, l2):
                    self.assertEqual(recv_status(listener), video)
                self.assertEqual(rtc_state(port, key)["rtp_packets"], 3)

    def test_rtc_port_requires_control_mode(self):
        with child(SERVER, "--rtmp", "--rtc-port", "0") as proc:
            proc.wait(timeout=5)
            self.assertNotEqual(proc.returncode, 0)
            logs = proc.stdout.read() + proc.stderr.read()
            self.assertNotIn(b"READY", logs)

    def test_idle_timeout_option_validation(self):
        invalid = (
            ("--rtmp", "--port", "0", "--http-port", "0", "--control-port", "1990",
             "--control-token", SECRET, "--rtc-idle-timeout-ms", "500"),
            ("--rtmp", "--port", "0", "--http-port", "0", "--control-port", "1990",
             "--control-token", SECRET, "--rtc-port", "0", "--rtc-idle-timeout-ms", "0"),
            ("--rtmp", "--port", "0", "--http-port", "0", "--control-port", "1990",
             "--control-token", SECRET, "--rtc-port", "0", "--rtc-idle-timeout-ms", "3600001"),
        )
        for args in invalid:
            with child(SERVER, *args) as proc:
                proc.wait(timeout=5)
                self.assertNotEqual(proc.returncode, 0)
                logs = proc.stdout.read() + proc.stderr.read()
                self.assertNotIn(b"READY", logs)
                self.assertNotIn(SECRET.encode(), logs)

    def test_duplicate_hello_publish_takeover_ping_and_idle_timeout(self):
        control_port = 1989
        key = "__defaultVhost__/rtc/L2_A2"
        with child(SERVER, "--rtmp", "--port", "0", "--http-port", "0",
                   "--control-port", str(control_port), "--control-token", SECRET,
                   "--rtc-port", "0", "--rtc-idle-timeout-ms", "400") as proc:
            _, _, rtc_port = ready(proc)
            expires = int(time.time() * 1000) + 60000
            self.assertEqual(register(control_port, TOKENS[0], key, "rtc_publish", expires)[0], 200)
            self.assertEqual(register(control_port, TOKENS[4], key, "rtc_publish", expires)[0], 200)
            self.assertEqual(register(control_port, TOKENS[1], key, "rtc_listen", expires)[0], 200)

            p1, p2, listener, outsider = (open_peer(rtc_port) for _ in range(4))
            try:
                packet = rtp_packet()
                self.assertEqual(hello_ok(p1, key, TOKENS[0], "publish"), b"HELLO_OK\n")
                self.assertEqual(hello_ok(listener, key, TOKENS[1], "listen"), b"HELLO_OK\n")
                p1.sendall(packet)
                self.assertEqual(recv_rtp(listener), packet)

                # Duplicate HELLO is idempotent and does not duplicate fan-out.
                self.assertEqual(hello_ok(p1, key, TOKENS[0], "publish"), b"HELLO_OK\n")
                self.assertEqual(hello_ok(listener, key, TOKENS[1], "listen"), b"HELLO_OK\n")
                state = rtc_state(control_port, key)
                self.assertEqual((state["publishers"], state["subscribers"]), (1, 1))
                self.assertEqual(state["generation"], 1)
                self.assertEqual(state["rtp_packets"], 1)
                p1.sendall(packet)
                self.assertEqual(recv_rtp(listener), packet)
                with self.assertRaises(socket.timeout):
                    recv_rtp(listener, 0.25)
                listener.sendall(f"HELLO {key} {TOKENS[0]} listen\n".encode())
                self.assertEqual(recv_status(listener), b"HELLO_DENIED\n")

                # Another address with a valid publish ticket takes over the stream.
                self.assertEqual(hello_ok(p2, key, TOKENS[4], "publish"), b"HELLO_OK\n")
                state = rtc_state(control_port, key)
                self.assertEqual((state["publishers"], state["subscribers"]), (1, 1))
                self.assertEqual(state["generation"], 2)
                self.assertEqual(state["rtp_packets"], 0)
                p1.sendall(packet)
                with self.assertRaises(socket.timeout):
                    recv_rtp(listener, 0.25)
                p2.sendall(packet)
                self.assertEqual(recv_rtp(listener), packet)

                # PING refreshes liveness and gets PONG; removed and unknown peers get nothing.
                listener.sendall(b"PING\n")
                self.assertEqual(recv_status(listener), b"PONG\n")
                for sock in (p1, outsider):
                    sock.sendall(b"PING\n")
                    with self.assertRaises(socket.timeout):
                        recv_status(sock, 0.25)

                # Idle timeout removes the endpoint without revoking the ticket.
                self.assertTrue(wait_until(
                    lambda: rtc_state(control_port, key)["subscribers"] == 0))
                self.assertEqual(recv_status(listener, 1.0), b"TIMEOUT\n")
                self.assertEqual(hello_ok(listener, key, TOKENS[1], "listen"), b"HELLO_OK\n")
                self.assertEqual(rtc_state(control_port, key)["subscribers"], 1)
            finally:
                for sock in (p1, p2, listener, outsider):
                    sock.close()
            proc.kill()
            proc.wait(timeout=5)
            logs = proc.stdout.read() + proc.stderr.read()
            for secret in ALL_SECRETS:
                self.assertNotIn(secret.encode(), logs)

    def test_multi_stream_isolation_and_state_cleanup(self):
        control_port = 1991
        k1 = "__defaultVhost__/rtc/M1"
        k2 = "__defaultVhost__/rtc/M2"
        with child(SERVER, "--rtmp", "--port", "0", "--http-port", "0",
                   "--control-port", str(control_port), "--control-token", SECRET,
                   "--rtc-port", "0") as proc:
            _, _, rtc_port = ready(proc)
            expires = int(time.time() * 1000) + 60000
            for token, key, purpose in (
                    (TOKENS[0], k1, "rtc_publish"), (TOKENS[1], k1, "rtc_listen"),
                    (TOKENS[4], k2, "rtc_publish"), (TOKENS[2], k2, "rtc_listen")):
                self.assertEqual(register(control_port, token, key, purpose, expires)[0], 200)

            p1, l1, p2, l2 = (open_peer(rtc_port) for _ in range(4))
            try:
                self.assertEqual(hello_ok(p1, k1, TOKENS[0], "publish"), b"HELLO_OK\n")
                self.assertEqual(hello_ok(l1, k1, TOKENS[1], "listen"), b"HELLO_OK\n")
                self.assertEqual(hello_ok(p2, k2, TOKENS[4], "publish"), b"HELLO_OK\n")
                self.assertEqual(hello_ok(l2, k2, TOKENS[2], "listen"), b"HELLO_OK\n")
                packet1 = rtp_packet(96, 111, 1)
                packet2 = rtp_packet(97, 222, 2)
                p1.sendall(packet1)
                self.assertEqual(recv_rtp(l1), packet1)
                with self.assertRaises(socket.timeout):
                    recv_rtp(l2, 0.25)
                p2.sendall(packet2)
                self.assertEqual(recv_rtp(l2), packet2)
                with self.assertRaises(socket.timeout):
                    recv_rtp(l1, 0.25)

                self.assertEqual(control(control_port, "POST", "/control/v1/grants/revoke",
                                         {"token": TOKENS[1]})[0], 200)
                p1.sendall(packet1)
                with self.assertRaises(socket.timeout):
                    recv_rtp(l1, 0.25)
                p2.sendall(packet2)
                self.assertEqual(recv_rtp(l2), packet2)
                self.assertEqual(rtc_state(control_port, k1)["subscribers"], 0)
                self.assertEqual(rtc_state(control_port, k2)["subscribers"], 1)

                for token in (TOKENS[4], TOKENS[2], TOKENS[0]):
                    self.assertEqual(control(control_port, "POST", "/control/v1/grants/revoke",
                                             {"token": token})[0], 200)
                for key in (k1, k2):
                    state = rtc_state(control_port, key)
                    self.assertEqual((state["publishers"], state["subscribers"]), (0, 0))
                    self.assertEqual(state["rtp_packets"], 0)
                    self.assertEqual(state["generation"], 0)
                    self.assertFalse(state["receiving"])
            finally:
                for sock in (p1, l1, p2, l2):
                    sock.close()
            proc.kill()
            proc.wait(timeout=5)
            logs = proc.stdout.read() + proc.stderr.read()
            for secret in ALL_SECRETS:
                self.assertNotIn(secret.encode(), logs)


if __name__ == "__main__":
    unittest.main(verbosity=2)
