#!/usr/bin/env python3
"""Loopback UDP impairment fixture for StreamRelay RTC tests (Linux only).

Pipe one command per line and consume its JSON reply. After READY <port>, use
mode none, mode outage, mode loss up|down <percent>, mode jitter up|down <ms>,
mode rate up|down <kbps>, mode drop-video up|down <count>,
mode hold-video up|down <1..1000 ms>, stats, or quit.
Up means client to server. Mode changes discard old scheduled packets; stats
count only datagrams observed by this process (not kernel drops). A forwarded
packet was accepted by send/sendto, not necessarily received by the peer.
"""
import argparse
from contextlib import ExitStack
import errno
import heapq
import json
import os
import random
import selectors
import socket
import sys
import time


HOST = "127.0.0.1"
MAX_CLIENTS = 8
MAX_PENDING = 1024
MAX_JITTER_MS = 60_000
MAX_RATE_BACKLOG_NS = 100_000_000
READ_BATCH = 32
MAX_COMMAND = 128
MAX_OUTPUT = 65536
OUTAGE_MS = 1000
MAX_VIDEO_HOLD_MS = 1000
NS_PER_MS = 1_000_000
MAX_RELEASE_RETRY_NS = 20 * NS_PER_MS
COUNTERS = (
    "received", "forwarded", "dropped_loss", "dropped_video", "dropped_outage",
    "delayed", "dropped_queue", "dropped_transition", "dropped_mapping", "dropped_socket",
    "socket_deferrals", "last_socket_errno",
)


def unix_ms():
    return time.time_ns() // 1_000_000


def rtp_type(packet):
    # Match StreamRelay's mux discriminator before removing the RTP marker bit.
    if (len(packet) >= 12 and packet[0] >> 6 == 2 and not 192 <= packet[1] <= 223
            and packet[1] & 0x7F in (96, 97)):
        return packet[1] & 0x7F
    return None


class Stage:
    def __init__(self, start_ns, start_ms, mode="none", direction="both", value=0):
        self.mode = mode
        self.direction = direction
        self.value = value
        self.start_ns = start_ns
        self.start_ms = start_ms
        self.rate_tail_ns = start_ns
        self.retry_after_ns = 0
        self.retry_end_ns = None
        self.counters = {d: dict.fromkeys(COUNTERS, 0) for d in ("up", "down")}

    def snapshot(self, now_ns, now_ms):
        snapshot = {
            "mode": self.mode,
            "direction": self.direction,
            "value": self.value,
            "start_ms": self.start_ms,
            "end_ms": now_ms,
            "elapsed_ms": (now_ns - self.start_ns) // NS_PER_MS,
            **self.counters,
        }
        if self.mode in ("outage", "hold-video"):
            snapshot["resume_ms"] = self.start_ms + self.value
        return snapshot


class Proxy:
    def __init__(self, resources, target, seed):
        self.resources = resources
        self.target = target
        self.clients = {}
        # poll handles redirected stdin/stdout, including regular files (epoll does not).
        self.events = resources.enter_context(getattr(selectors, "PollSelector")())
        self.frontend = self.open_socket()
        self.events.register(self.frontend, selectors.EVENT_READ)
        self.input_fd = sys.stdin.fileno()
        self.output_fd = sys.stdout.fileno()
        for fd in (self.input_fd, self.output_fd):
            resources.callback(os.set_blocking, fd, os.get_blocking(fd))
        for fd in (self.input_fd, self.output_fd):
            os.set_blocking(fd, False)
        self.events.register(self.input_fd, selectors.EVENT_READ)
        self.output = bytearray()
        self.output_overflow = False
        self.quit_deadline = None
        self.input_line = bytearray()
        self.oversized_input = False
        self.stage = Stage(time.monotonic_ns(), unix_ms())
        self.random = random.Random(seed)
        self.pending = []
        self.serial = 0

    def open_socket(self):
        sock = self.resources.enter_context(socket.socket(socket.AF_INET, socket.SOCK_DGRAM))
        sock.setblocking(False)
        sock.bind((HOST, 0))
        return sock

    def receive(self, sock, client):
        for _ in range(READ_BATCH):
            try:
                if client is None:
                    packet, address = sock.recvfrom(65535)
                    self.receive_up(packet, address)
                else:
                    packet = sock.recv(65535)
                    self.stage.counters["down"]["received"] += 1
                    self.route("down", self.frontend, packet, client)
            except (BlockingIOError, ConnectionRefusedError):
                return

    def receive_up(self, packet, address):
        if address[0] != HOST or address == self.target:
            return
        counts = self.stage.counters["up"]
        counts["received"] += 1
        upstream = self.clients.get(address)
        if upstream is None:
            if len(self.clients) >= MAX_CLIENTS:
                counts["dropped_mapping"] += 1
                return
            upstream = self.open_socket()
            upstream.connect(self.target)
            self.clients[address] = upstream
            self.events.register(upstream, selectors.EVENT_READ, address)
        self.route("up", upstream, packet)

    def route(self, direction, sock, packet, address=None):
        stage = self.stage
        if stage.mode == "outage" and time.monotonic_ns() - stage.start_ns < OUTAGE_MS * NS_PER_MS:
            stage.counters[direction]["dropped_outage"] += 1
            return
        if stage.direction == direction:
            payload_type = rtp_type(packet)
            counts = stage.counters[direction]
            if (stage.mode == "loss" and payload_type is not None
                    and self.random.random() * 100 < stage.value):
                counts["dropped_loss"] += 1
                return
            if (stage.mode == "drop-video" and payload_type == 96
                    and counts["dropped_video"] < stage.value):
                counts["dropped_video"] += 1
                return
            if stage.mode == "hold-video" and payload_type == 96:
                deadline = stage.start_ns + stage.value * NS_PER_MS
                # All held packets share a deadline. Use the serial for FIFO
                # even when a batch spans multiple release_due calls.
                if self.pending or time.monotonic_ns() < deadline:
                    self.enqueue(deadline, direction, sock, packet, address)
                    return
            if stage.mode == "jitter" and payload_type is not None and stage.value > 0:
                deadline = time.monotonic_ns() + int(self.random.random() * stage.value * NS_PER_MS)
                self.enqueue(deadline, direction, sock, packet, address)
                return
            if stage.mode == "rate" and payload_type is not None:
                # Per-direction aggregate, paced by UDP payload bytes, no idle credit.
                now = time.monotonic_ns()
                spacing = (len(packet) * 8 * NS_PER_MS + stage.value - 1) // stage.value
                deadline = max(now, stage.rate_tail_ns) + spacing
                # Allow one datagram on an idle link even if its own serialization exceeds the cap.
                if stage.rate_tail_ns > now and deadline - now > MAX_RATE_BACKLOG_NS:
                    counts["dropped_queue"] += 1
                elif self.enqueue(deadline, direction, sock, packet, address):
                    stage.rate_tail_ns = deadline
                return
        self.forward(direction, sock, packet, address)

    def enqueue(self, deadline, direction, sock, packet, address):
        counts = self.stage.counters[direction]
        if len(self.pending) >= MAX_PENDING:
            counts["dropped_queue"] += 1
            return False
        self.serial += 1
        heapq.heappush(self.pending, (deadline, self.serial, direction, sock, packet, address))
        counts["delayed"] += 1
        return True

    def next_release(self):
        return max(self.pending[0][0], self.stage.retry_after_ns)

    def release_due(self):
        for _ in range(READ_BATCH):
            if not self.pending or self.next_release() > time.monotonic_ns():
                return
            _, _, direction, sock, packet, address = self.pending[0]
            if not self.forward(direction, sock, packet, address, releasing=True):
                return
            heapq.heappop(self.pending)

    def forward(self, direction, sock, packet, address=None, *, releasing=False):
        stage = self.stage
        counts = stage.counters[direction]
        try:
            if address is None:
                sock.send(packet)
            else:
                sock.sendto(packet, address)
        except OSError as error:
            counts["last_socket_errno"] = error.errno or 0
            if (releasing and stage.mode == "hold-video"
                    and error.errno in (errno.EAGAIN, errno.EWOULDBLOCK)):
                # A burst can fill the nonblocking UDP send buffer. Keep the
                # head in the heap and yield to control/audio before retrying.
                # One shared budget covers the entire burst, not each packet.
                now = time.monotonic_ns()
                if stage.retry_end_ns is None:
                    stage.retry_end_ns = now + MAX_RELEASE_RETRY_NS
                if now < stage.retry_end_ns:
                    stage.retry_after_ns = min(now + NS_PER_MS, stage.retry_end_ns)
                    counts["socket_deferrals"] += 1
                    return False
            counts["dropped_socket"] += 1
        else:
            counts["forwarded"] += 1
        return True

    def reply(self, response):
        line = (json.dumps(response, separators=(",", ":")) + "\n").encode("ascii")
        if len(self.output) + len(line) > MAX_OUTPUT:
            self.output_overflow = True
            return
        self.queue_output(line)

    def queue_output(self, line):
        if not self.output:
            self.events.register(self.output_fd, selectors.EVENT_WRITE)
        self.output.extend(line)

    def write_output(self):
        try:
            written = os.write(self.output_fd, self.output)
        except BlockingIOError:
            return
        del self.output[:written]
        if not self.output:
            self.events.unregister(self.output_fd)
            if self.output_overflow:
                self.output_overflow = False
                self.reply({"event": "error", "error": "discarded replies: stdout backlog"})

    def discard_pending(self):
        for _, _, direction, _, _, _ in self.pending:
            self.stage.counters[direction]["dropped_transition"] += 1
        self.pending.clear()

    def snapshot(self, now_ns, now_ms):
        # Mappings survive mode changes. Only report the count, never addresses.
        return dict(self.stage.snapshot(now_ns, now_ms),
                    sources=len(self.clients), capacity=MAX_CLIENTS)

    def switch(self, mode, direction, value, now_ns, now_ms):
        self.discard_pending()
        previous = self.snapshot(now_ns, now_ms)
        self.stage = Stage(now_ns, now_ms, mode, direction, value)
        self.reply({"event": "mode", "previous": previous,
                    "current": self.snapshot(now_ns, now_ms)})

    def parse_mode(self, words):
        if words == [b"mode", b"none"]:
            return "none", "both", 0
        if words == [b"mode", b"outage"]:
            return "outage", "both", OUTAGE_MS
        if len(words) != 4 or words[0] != b"mode" or words[2] not in (b"up", b"down"):
            return None
        if words[1] == b"loss":
            try:
                percentage = float(words[3])
            except ValueError:
                return None
            if 0 <= percentage <= 100:
                return "loss", words[2].decode("ascii"), percentage
        if words[3].isdigit():
            value = int(words[3])
            direction = words[2].decode("ascii")
            if words[1] == b"drop-video" and value > 0:
                return "drop-video", direction, value
            if words[1] == b"hold-video" and 1 <= value <= MAX_VIDEO_HOLD_MS:
                return "hold-video", direction, value
            if words[1] == b"jitter" and value <= MAX_JITTER_MS:
                return "jitter", direction, value
            if words[1] == b"rate" and value > 0:
                return "rate", direction, value
        return None

    def command(self, line):
        words = line.split()
        now_ns, now_ms = time.monotonic_ns(), unix_ms()
        mode = self.parse_mode(words)
        if mode is not None:
            self.switch(*mode, now_ns, now_ms)
        elif words in ([b"stats"], [b"quit"]):
            self.reply({"event": words[0].decode("ascii"),
                        "current": self.snapshot(now_ns, now_ms)})
            return words == [b"quit"]
        else:
            self.reply({"event": "error", "error": "invalid command"})
        return False

    def read_input(self):
        try:
            data = os.read(self.input_fd, 4096)
        except BlockingIOError:
            return False
        if not data:
            return True
        if self.quit_deadline is not None:
            return False
        for byte in data:
            if byte == 10:
                if self.command(b"" if self.oversized_input else bytes(self.input_line)):
                    # Don't wait indefinitely for a controller that never reads the reply.
                    self.quit_deadline = time.monotonic() + 0.25
                    return False
                self.input_line.clear()
                self.oversized_input = False
            elif len(self.input_line) == MAX_COMMAND:
                self.oversized_input = True
            else:
                self.input_line.append(byte)
        return False

    def run(self):
        self.queue_output(f"READY {self.frontend.getsockname()[1]}\n".encode("ascii"))
        while True:
            timeout = None
            if self.quit_deadline is not None:
                timeout = self.quit_deadline - time.monotonic()
                if not self.output or timeout <= 0:
                    return
            elif self.pending:
                timeout = max(0, self.next_release() - time.monotonic_ns()) / 1_000_000_000
            # Control wins over already-ready UDP work when a new stage begins.
            ready = self.events.select(timeout)
            for key, _ in sorted(ready, key=lambda event: event[0].fd != self.input_fd):
                if key.fd == self.input_fd:
                    if self.read_input():
                        return
                elif key.fd == self.output_fd:
                    try:
                        self.write_output()
                    except BrokenPipeError:
                        return
                elif self.quit_deadline is None and isinstance(key.fileobj, socket.socket):
                    self.receive(key.fileobj, key.data)
            if self.quit_deadline is None:
                self.release_due()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, required=True, help="loopback RTC UDP port")
    parser.add_argument("--seed", type=int, default=43)
    args = parser.parse_args()
    if not 1 <= args.port <= 65535:
        parser.error("--port must be in 1..65535")
    with ExitStack() as resources:
        Proxy(resources, (HOST, args.port), args.seed).run()


if __name__ == "__main__":
    main()
