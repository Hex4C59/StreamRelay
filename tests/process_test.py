"""StreamRelay black-box tests. Only the server executable is passed in."""
import contextlib
import os
import re
import resource
import selectors
import signal
import socket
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
    match = re.fullmatch(rb"READY tcp://127\.0\.0\.1:(\d+)\n", line)
    if not match or int(match[1]) == 0:
        raise AssertionError(f"unexpected startup line {line!r}")
    return HOST, int(match[1])


def receive(sock, size):
    data = bytearray()
    deadline = time.monotonic() + 2
    while len(data) < size:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError("incomplete echo")
        sock.settimeout(remaining)
        block = sock.recv(size - len(data))
        if not block:
            raise EOFError(f"only {len(data)} of {size} bytes")
        data.extend(block)
    return bytes(data)


def expect_event(proc, event):
    with selectors.DefaultSelector() as selector:
        selector.register(proc.stderr, selectors.EVENT_READ)
        deadline = time.monotonic() + 2
        while selector.select(max(0, deadline - time.monotonic())):
            line = proc.stderr.readline()
            if not line:
                break
            if event in line:
                return
        raise AssertionError(f"missing event {event!r}")


class Process(unittest.TestCase):
    def test_harness(self):
        with self.assertRaises(subprocess.TimeoutExpired):
            with child(sys.executable, "-c", "import time; time.sleep(20)") as proc:
                proc.wait(timeout=0.05)
        self.assertIsNotNone(proc.returncode)
        with self.assertRaises(ChildProcessError):
            os.waitpid(proc.pid, os.WNOHANG)


    def fail_start(self, args, reason, **options):
        with child(SERVER, *args, **options) as proc:
            out, err = proc.communicate(timeout=5)
            self.assertGreater(proc.returncode, 0)
            self.assertNotIn(b"READY", out)
            self.assertIn(b"START_FAILED", err)
            self.assertIn(reason.encode(), err)

    def test_ac02(self):
        self.fail_start([], "--echo")
        cases = [["--echo"], ["--unknown"], ["--port"],
                 ["--port", "1", "--port", "2"]]
        for key, low, high in [("--port", 0, 65535), ("--workers", 1, 32),
                               ("--idle-timeout-ms", 1, 3600000),
                               ("--write-timeout-ms", 1, 3600000)]:
            for invalid in [str(low - 1), str(high + 1), "+1", "3x", "9" * 30, ""]:
                cases.append([key, invalid])
        for args in cases:
            with self.subTest(args=args):
                self.fail_start(["--echo", *args], args[0])


    def test_ac03(self):
        with socket.socket() as listener:
            listener.bind((HOST, 0))
            listener.listen()
            addr = listener.getsockname()
            self.fail_start(["--echo", "--port", str(addr[1])], "bind")
            with socket.create_connection(addr, 2):
                listener.settimeout(2)
                listener.accept()[0].close()


    def test_ac01(self):
        for args in ([], ["--workers", "1"], ["--port", "0", "--workers", "2"]):
            with self.subTest(args=args), child(SERVER, "--echo", *args) as proc:
                address = ready(proc)
                for _ in range(3):
                    with socket.create_connection(address, 2) as client:
                        client.sendall(b"\0ping")
                        self.assertEqual(client.recv(5, socket.MSG_WAITALL), b"\0ping")
                self.assertIsNone(proc.poll())


    def test_ac04(self):
        def limit_fds():
            resource.setrlimit(resource.RLIMIT_NOFILE, (24, 24))

        with socket.socket() as reserve:
            reserve.bind((HOST, 0))
            addr = reserve.getsockname()
        self.fail_start(["--echo", "--workers", "32", "--port", str(addr[1])],
                        "worker", preexec_fn=limit_fds)
        with socket.socket() as retry:
            retry.bind(addr)


    def test_ac07(self):
        port = "0"
        for sig in (signal.SIGINT, signal.SIGTERM, signal.SIGINT):
            with child(SERVER, "--echo", "--port", port) as proc:
                addr = ready(proc)
                if port != "0":
                    self.assertEqual(port, str(addr[1]))
                    with socket.create_connection(addr, 2) as sock:
                        sock.sendall(b"x")
                        self.assertEqual(sock.recv(1), b"x")
                port = str(addr[1])
                proc.send_signal(sig)
                out, err = proc.communicate(timeout=5)
                self.assertEqual(proc.returncode, 0, err)
                self.assertNotIn(b"READY", out)


    def test_ac08(self):
        sample = b"\x00\n\xff" + "小林".encode()
        with child(SERVER, "--echo") as proc, socket.create_connection(ready(proc), 2) as client:
            for data, step in [(sample, 1), (sample * 20, 180), (sample * 16384, 3041)]:
                for i in range(0, len(data), step):
                    client.sendall(data[i:i + step])
                self.assertEqual(receive(client, len(data)), data)
            client.sendall(b"again")
            self.assertEqual(receive(client, 5), b"again")


    def test_ac10(self):
        with child(SERVER, "--echo", "--workers", "1") as proc:
            addr = ready(proc)
            with socket.create_connection(addr, 2) as big, socket.create_connection(addr, 2) as other:
                data = bytes(range(256)) * 768
                big.sendall(data)
                other.sendall(b"short")
                self.assertEqual(receive(other, 5), b"short")
                self.assertEqual(receive(big, len(data)), data)


    def test_ac11(self):
        import struct
        with child(SERVER, "--echo", "--workers", "1") as proc:
            addr = ready(proc)
            with socket.create_connection(addr, 2) as healthy:
                for reset in (False, True):
                    with socket.create_connection(addr, 2) as client:
                        client.sendall(b"x" * 32768)
                        if reset:
                            client.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
                        else:
                            client.shutdown(socket.SHUT_WR)
                            self.assertEqual(receive(client, 32768), b"x" * 32768)
                            self.assertEqual(client.recv(1), b"")
                    healthy.sendall(b"ok")
                    self.assertEqual(receive(healthy, 2), b"ok")


    def test_ac12(self):
        with child(SERVER, "--echo", "--workers", "1") as proc:
            addr = ready(proc)
            with socket.create_connection(addr, 2) as healthy, socket.socket() as slow:
                slow.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
                slow.settimeout(2)
                slow.connect(addr)
                slow.sendall(b"s" * 150000)
                expect_event(proc, b"write_blocked")
                payload = bytes(range(256)) * 16
                healthy.sendall(payload)
                self.assertEqual(receive(healthy, len(payload)), payload)
                try:
                    slow.sendall(b"s" * 300000)
                except ConnectionResetError:
                    pass
                expect_event(proc, b"output_limit")
                healthy.sendall(payload)
                self.assertEqual(receive(healthy, len(payload)), payload)
                with socket.create_connection(addr, 2) as fresh:
                    fresh.sendall(b"alive")
                    self.assertEqual(receive(fresh, 5), b"alive")


    def test_ac13(self):
        with child(SERVER, "--echo", "--idle-timeout-ms", "100") as proc:
            with socket.create_connection(ready(proc), 2) as idle:
                expect_event(proc, b"idle_timeout")
                self.assertEqual(idle.recv(1), b"")


    def test_ac14(self):
        with child(SERVER, "--echo", "--write-timeout-ms", "250") as proc:
            with socket.socket() as slow:
                slow.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
                slow.settimeout(2)
                slow.connect(ready(proc))
                slow.sendall(b"x" * 150000)
                expect_event(proc, b"write_blocked")
                slow.sendall(b"more input")
                expect_event(proc, b"write_timeout")


    def test_ac15(self):
        with child(SERVER, "--echo") as proc, contextlib.ExitStack() as stack:
            addr = ready(proc)
            clients = []
            for _ in range(256):
                sock = stack.enter_context(socket.create_connection(addr, 2))
                sock.sendall(b"a")
                self.assertEqual(receive(sock, 1), b"a")
                clients.append(sock)
            with socket.create_connection(addr, 2) as extra:
                self.assertEqual(extra.recv(1), b"")
            expect_event(proc, b"connection_limit")
            clients[0].shutdown(socket.SHUT_WR)
            self.assertEqual(clients[0].recv(1), b"")
            with socket.create_connection(addr, 2) as replacement:
                for sock in (clients[-1], replacement):
                    sock.sendall(b"b")
                    self.assertEqual(receive(sock, 1), b"b")


    def test_ac05(self):
        with child(SERVER, "--echo", "--workers", "1") as proc, socket.socket() as slow:
            addr = ready(proc)
            slow.settimeout(2)
            slow.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
            slow.connect(addr)
            data = b"a" * 150000
            slow.sendall(data)
            expect_event(proc, b"write_blocked")
            # One round trip on the same worker lets it consume the last slice.
            with socket.create_connection(addr, 2) as probe:
                probe.sendall(b"barrier")
                self.assertEqual(receive(probe, 7), b"barrier")
            proc.terminate()
            expect_event(proc, b"DRAINING")
            with self.assertRaises(ConnectionRefusedError):
                socket.create_connection(addr, 1)
            self.assertEqual(receive(slow, len(data)), data)
            self.assertEqual(slow.recv(1), b"")
            self.assertEqual(proc.wait(timeout=1.5), 0)


    def test_ac06(self):
        with child(SERVER, "--echo", "--workers", "2", "--write-timeout-ms", "1000") as proc:
            addr = ready(proc)
            with contextlib.ExitStack() as stack:
                for _ in range(2):
                    slow = stack.enter_context(socket.socket())
                    slow.settimeout(2)
                    slow.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
                    slow.connect(addr)
                    slow.sendall(b"x" * 150000)
                    expect_event(proc, b"write_blocked")
                with socket.create_connection(addr, 1) as healthy:
                    healthy.sendall(b"ok")
                    self.assertEqual(receive(healthy, 2), b"ok")
                    start = time.monotonic()
                    proc.terminate()
                    expect_event(proc, b"DRAINING")
                    healthy.settimeout(0.75)
                    self.assertEqual(healthy.recv(1), b"")
                    time.sleep(max(0, start + 1 - time.monotonic()))
                    proc.send_signal(signal.SIGINT)
                    _, err = proc.communicate(timeout=4)
                    elapsed = time.monotonic() - start
                    self.assertEqual(proc.returncode, 0, err)
                    self.assertGreaterEqual(elapsed, 1.95)
                    self.assertLess(elapsed, 2.8)
                    self.assertEqual(err.count(b"drain_timeout"), 2)


    def test_ac06_full_diagnostics_pipe(self):
        reader, writer = os.pipe()
        with os.fdopen(reader, "rb"), os.fdopen(writer, "wb") as pipe:
            os.set_blocking(writer, False)
            with self.assertRaises(BlockingIOError):
                while True:
                    os.write(writer, b"x" * 4096)
            os.set_blocking(writer, True)
            with subprocess.Popen([SERVER, "--echo"], stdout=subprocess.PIPE,
                                  stderr=pipe) as proc:
                try:
                    ready(proc)
                    proc.terminate()
                    self.assertEqual(proc.wait(timeout=3), 0)
                finally:
                    if proc.poll() is None:
                        proc.kill()


if __name__ == "__main__":
    unittest.main()
