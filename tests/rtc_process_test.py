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


def control(port, method, path, form=None):
    data = urllib.parse.urlencode(form).encode() if form is not None else None
    req = urllib.request.Request(f"http://{HOST}:{port}{path}", data=data, method=method,
                                 headers={"X-Control-Token": SECRET})
    try:
        with urllib.request.urlopen(req, timeout=3) as resp:
            return resp.status, json.loads(resp.read().decode())
    except urllib.error.HTTPError as err:
        return err.code, json.loads(err.read().decode())


def register(control_port, token, stream_key, purpose, expires_at_ms):
    return control(control_port, "POST", "/control/v1/grants", {
        "token": token,
        "stream_key": stream_key,
        "purpose": purpose,
        "expires_at_ms": str(expires_at_ms),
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


class RtcProcessTest(unittest.TestCase):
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

    def test_rtc_port_requires_control_mode(self):
        with child(SERVER, "--rtmp", "--rtc-port", "0") as proc:
            proc.wait(timeout=5)
            self.assertNotEqual(proc.returncode, 0)
            logs = proc.stdout.read() + proc.stderr.read()
            self.assertNotIn(b"READY", logs)


if __name__ == "__main__":
    unittest.main(verbosity=2)
