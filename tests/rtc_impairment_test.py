"""AC-RTC-17: loopback UDP processes and controlled send backpressure."""
from contextlib import ExitStack
import errno
import json
import re
import runpy
import select
import socket
import subprocess
import sys
import time
import unittest
from unittest import mock


TOOL = sys.argv.pop(1)
HOST = "127.0.0.1"
SECRET = b"fixture-only-opaque-test-value"
# Hand-written multiplexed samples: RTP v2 with marker (PT96/97) and RTCP PLI.
VIDEO = bytes.fromhex("80 e0 00 00 00 00 00 00 01 02 03 04 65")
AUDIO = bytes.fromhex("80 e1 00 00 00 00 00 00 05 06 07 08 01")
PLI = bytes.fromhex("81 ce 00 02 12 34 56 78 01 02 03 04")


def video(seq):
    return VIDEO[:2] + seq.to_bytes(2, "big") + VIDEO[4:]


class HeldBurstTest(unittest.TestCase):
    """Deterministic clock and send errors, independent of kernel buffer sizes."""

    def setUp(self):
        module = runpy.run_path(TOOL)
        cls = module["Proxy"]
        self.proxy = object.__new__(cls)
        self.proxy.pending = []
        self.proxy.serial = 0
        self.proxy.clients = {}
        self.proxy.reply = lambda response: setattr(self, "reply", response)
        self.now = 0
        clock = mock.patch.object(module["time"], "monotonic_ns", side_effect=lambda: self.now)
        clock.start()
        self.addCleanup(clock.stop)
        self.stage = self.proxy.stage = module["Stage"](0, 0, "hold-video", "up", 800)
        self.tx = mock.Mock()
        self.counts = self.stage.counters["up"]

    def queue(self, packet):
        self.counts["received"] += 1
        self.proxy.route("up", self.tx, packet)

    def hold_then_block(self):
        self.queue(video(1))
        self.queue(video(2))
        self.now = 800_000_000
        self.tx.send.side_effect = BlockingIOError(errno.EAGAIN, "temporarily full")
        self.proxy.release_due()

    def test_blocked_head_stays_first_and_control_flows(self):
        self.hold_then_block()
        self.assertEqual(len(self.proxy.pending), 2)
        self.assertEqual(self.counts["dropped_socket"], 0)
        self.assertEqual(self.tx.send.call_count, 1)
        self.tx.send.side_effect = None
        self.queue(video(3))
        self.queue(AUDIO)
        self.proxy.route("down", self.tx, PLI, (HOST, 1000))
        self.tx.sendto.assert_called_once_with(PLI, (HOST, 1000))
        # Another ready event may call release_due before the retry timer.
        self.now += 999_999
        self.proxy.release_due()
        self.assertEqual(self.tx.send.call_args_list, [mock.call(video(1)), mock.call(AUDIO)])
        self.now += 1
        self.proxy.release_due()
        self.assertEqual(self.tx.send.call_args_list[2:], [mock.call(video(i)) for i in (1, 2, 3)])
        self.assertFalse(self.proxy.pending)
        self.assertEqual((self.counts["forwarded"], self.counts["received"], self.counts["delayed"]), (4, 4, 3))
        self.assertEqual((self.counts["socket_deferrals"], self.counts["last_socket_errno"]), (1, errno.EAGAIN))

    def test_expired_budget_is_per_burst_not_per_packet(self):
        self.hold_then_block()
        for _ in range(19):
            self.now += 1_000_000
            self.proxy.release_due()
            self.assertEqual(len(self.proxy.pending), 2)
        self.now += 1_000_000
        self.proxy.release_due()
        self.assertFalse(self.proxy.pending)
        self.assertEqual((self.counts["dropped_socket"], self.counts["forwarded"]), (2, 0))
        self.assertEqual(self.counts["socket_deferrals"], 20)
        self.assertEqual(self.tx.send.call_count, 22)

    def test_switch_counts_deferred_head_once(self):
        self.hold_then_block()
        self.proxy.switch("none", "both", 0, self.now, 800)
        self.tx.send.side_effect = None
        self.now += 2_000_000
        self.proxy.release_due()
        self.assertEqual((self.counts["dropped_transition"], self.counts["dropped_socket"]), (2, 0))
        self.assertEqual(self.tx.send.call_count, 1)
        up = self.reply["current"]["up"]
        self.assertEqual((up["socket_deferrals"], up["last_socket_errno"]), (0, 0))

    def test_permanent_error_and_non_held_packet_are_not_retried(self):
        self.queue(video(1))
        self.now = 800_000_000
        self.tx.send.side_effect = ConnectionRefusedError(errno.ECONNREFUSED, "unavailable")
        self.proxy.release_due()
        self.assertFalse(self.proxy.pending)
        self.assertEqual((self.counts["dropped_socket"], self.counts["last_socket_errno"]), (1, errno.ECONNREFUSED))
        self.tx.send.side_effect = BlockingIOError(errno.EAGAIN, "full")
        self.queue(AUDIO)
        self.assertFalse(self.proxy.pending)
        self.assertEqual((self.counts["dropped_socket"], self.counts["socket_deferrals"]), (2, 0))

    def test_downlink_retries_sendto_with_original_address(self):
        self.stage.direction = "down"
        addr = (HOST, 1001)
        self.proxy.route("down", self.tx, video(1), addr)
        self.now = 800_000_000
        self.tx.sendto.side_effect = [BlockingIOError(errno.EWOULDBLOCK, "retry"), None]
        self.proxy.release_due()
        self.now += 1_000_000
        self.proxy.release_due()
        self.assertEqual(self.tx.sendto.call_args_list, [mock.call(video(1), addr)] * 2)
        self.assertEqual(self.stage.counters["down"]["forwarded"], 1)


class ImpairmentTest(unittest.TestCase):
    def setUp(self):
        self.resources = ExitStack()
        self.addCleanup(self.resources.close)
        self.server = self.udp_socket()
        self.start_proxy()

    def start_proxy(self):
        self.process = self.resources.enter_context(subprocess.Popen(
            [sys.executable, "-I", "-B", TOOL, "--port",
             str(self.server.getsockname()[1]), "--seed", "43"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, bufsize=0,
        ))
        self.resources.callback(self.stop_process, self.process)
        stdin, stdout, stderr = self.process.stdin, self.process.stdout, self.process.stderr
        if stdin is None or stdout is None or stderr is None:
            raise AssertionError("fixture must own all three pipes")
        self.stdin, self.stdout, self.stderr = stdin, stdout, stderr
        match = re.fullmatch(rb"READY (\d+)\n", self.read_line())
        if match is None:
            raise AssertionError("expected READY with a UDP port")
        self.address = HOST, int(match[1])

    @staticmethod
    def stop_process(process):
        if process.poll() is None:
            process.kill()
        process.wait(timeout=5)

    def udp_socket(self):
        sock = self.resources.enter_context(socket.socket(socket.AF_INET, socket.SOCK_DGRAM))
        sock.bind((HOST, 0))
        sock.settimeout(1)
        return sock

    def read_line(self):
        self.assertTrue(select.select([self.stdout], [], [], 3)[0],
                        "tool did not respond on stdout")
        return self.stdout.readline()

    def command(self, command):
        self.stdin.write(command + b"\n")
        line = self.read_line()
        self.assertNotIn(SECRET, line)
        return json.loads(line)

    def open_peer(self):
        client = self.udp_socket()
        hello = b"HELLO key " + SECRET + b" listen\n"
        client.sendto(hello, self.address)
        packet, upstream = self.server.recvfrom(65535)
        self.assertEqual(packet, hello)
        self.assertEqual(upstream[0], HOST)
        self.server.sendto(b"HELLO_OK\n", upstream)
        self.assertEqual(client.recvfrom(65535), (b"HELLO_OK\n", self.address))
        return client, upstream

    def test_hold_video_releases_in_order_only_in_selected_direction(self):
        client, upstream = self.open_peer()
        for direction in ("up", "down"):
            sender, receiver = (client, self.server) if direction == "up" else (self.server, client)
            target, opposite = (self.address, upstream) if direction == "up" else (upstream, self.address)
            start = time.monotonic()
            change = self.command(f"mode hold-video {direction} 320".encode())
            self.assertEqual(change["event"], "mode")
            stage = change["current"]
            self.assertEqual(stage["resume_ms"], stage["start_ms"] + 320)
            # Larger than a proxy read batch. The audio and feedback are
            # barriers proving the proxy has already read the video.
            packets = [video(seq) for seq in range(70)]
            for packet in packets + [AUDIO, PLI, b"PING\n"]:
                sender.sendto(packet, target)
            receiver.sendto(VIDEO, opposite)
            for packet in (AUDIO, PLI, b"PING\n"):
                self.assertEqual(receiver.recvfrom(65535)[0], packet)
            self.assertEqual(sender.recvfrom(65535)[0], VIDEO)
            self.assertEqual(receiver.recvfrom(65535)[0], packets[0])
            self.assertGreaterEqual(time.monotonic() - start, 0.310)
            sender.sendto(video(70), target)
            for packet in packets[1:] + [video(70)]:
                self.assertEqual(receiver.recvfrom(65535)[0], packet)
            end = self.command(b"mode none")["previous"]
            counts = end[direction]
            self.assertGreaterEqual(counts["delayed"], 70)
            self.assertEqual((counts["received"], counts["forwarded"]), (74, 74))
            self.assertEqual(end["down" if direction == "up" else "up"]["delayed"], 0)

    def test_hold_video_releases_a_full_payload_burst(self):
        client, _ = self.open_peer()
        self.server.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024 * 1024)
        self.server.settimeout(2)
        packets = [video(i).ljust(1200, b"x") for i in range(170)]
        self.assertEqual(self.command(b"mode hold-video up 800")["event"], "mode")
        fences = 0
        for first in range(0, len(packets), 16):
            for packet in packets[first:first + 16]:
                client.sendto(packet, self.address)
            # Keep intake below the receive buffer. Only release is bursty.
            client.sendto(AUDIO, self.address)
            self.assertEqual(self.server.recvfrom(65535)[0], AUDIO)
            fences += 1
        for packet in packets:
            self.assertEqual(self.server.recvfrom(65535)[0], packet)
        counts = self.command(b"mode none")["previous"]["up"]
        self.assertEqual((counts["received"], counts["forwarded"]), (170 + fences,) * 2)
        self.assertEqual((counts["delayed"], counts["dropped_socket"]), (170, 0))
        self.assertLessEqual(counts["socket_deferrals"], 20)
        self.assertEqual(counts["last_socket_errno"], errno.EAGAIN if counts["socket_deferrals"] else 0)

    def test_hold_validation_and_early_switch(self):
        client, _ = self.open_peer()
        for value in (b"0", b"1001", b"-1", b"0.5"):
            self.assertEqual(self.command(b"mode hold-video up " + value)["event"], "error")
        for value in (b"1", b"1000"):
            self.assertEqual(self.command(b"mode hold-video up " + value)["event"], "mode")
        client.sendto(VIDEO, self.address)
        client.sendto(AUDIO, self.address)
        self.assertEqual(self.server.recvfrom(65535)[0], AUDIO)
        stage = self.command(b"mode none")["previous"]["up"]
        self.assertEqual((stage["delayed"], stage["dropped_transition"], stage["forwarded"]), (1, 1, 1))

    def test_stage_protocol_and_cleanup(self):
        empty = self.command(b"stats")["current"]
        self.assertEqual((empty["sources"], empty["capacity"]), (0, 8))
        client, upstream = self.open_peer()
        self.assertEqual(self.command(b"stats")["current"]["up"]["forwarded"], 1)
        self.assertEqual(self.command(b"mode " + SECRET),
                         {"event": "error", "error": "invalid command"})
        change = self.command(b"mode none")
        self.assertEqual(change["event"], "mode")
        previous, current = change["previous"], change["current"]
        for stage in (previous, current):
            self.assertEqual((stage["sources"], stage["capacity"]), (1, 8))
        self.assertEqual(previous["mode"], "none")
        self.assertLessEqual(previous["start_ms"], previous["end_ms"])
        self.assertEqual(previous["end_ms"], current["start_ms"])
        self.assertGreaterEqual(previous["elapsed_ms"], 0)
        self.assertEqual(current["up"]["received"], 0)
        self.assertEqual(previous["down"]["forwarded"], 1)
        self.assertEqual(self.command(b"quit")["event"], "quit")
        self.assertEqual(self.process.wait(timeout=2), 0)
        self.assertEqual(self.stderr.read(), b"")
        for address in (self.address, upstream):
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as reusable:
                reusable.bind(address)
        self.start_proxy()
        self.stdin.close()
        self.assertEqual(self.process.wait(timeout=2), 0)

    def receive_until(self, sock, sentinel):
        packets = []
        while True:
            packet, _ = sock.recvfrom(65535)
            if packet == sentinel:
                return packets
            packets.append(packet)

    def test_seeded_loss_targets_only_the_selected_rtp_direction(self):
        def exercise(direction):
            client, upstream = self.open_peer()
            self.assertEqual(self.command(f"mode loss {direction} 50".encode())["current"]["value"], 50)
            up, down = [], []
            for seq in range(32):
                for packet in (video(seq), AUDIO, PLI, b"PING\n"):
                    client.sendto(packet, self.address)
                    self.server.sendto(packet, upstream)
                client.sendto(b"end-up", self.address)
                self.server.sendto(b"end-down", upstream)
                up.extend(self.receive_until(self.server, b"end-up"))
                down.extend(self.receive_until(client, b"end-down"))
            self.assertEqual(up.count(PLI), 32)
            self.assertEqual(down.count(PLI), 32)
            self.assertEqual(up.count(b"PING\n"), 32)
            self.assertEqual(down.count(b"PING\n"), 32)
            selected, unaffected = (up, down) if direction == "up" else (down, up)
            self.assertEqual(len(unaffected), 128)
            self.assertGreater(len(selected), 64)
            self.assertLess(len(selected), 128)
            stats = self.command(b"mode none")["previous"]
            self.assertEqual(stats[direction]["dropped_loss"], 128 - len(selected))
            self.assertEqual(stats["down" if direction == "up" else "up"]["dropped_loss"], 0)
            self.assertEqual(stats[direction]["received"], 160)
            return selected

        first = exercise("up")
        self.start_proxy()
        self.assertEqual(exercise("up"), first)
        exercise("down")

    def test_jitter_delays_only_selected_rtp_within_configured_range(self):
        client, upstream = self.open_peer()
        self.assertEqual(self.command(b"mode jitter down 250")["event"], "mode")
        start = time.monotonic()
        for seq in range(8):
            self.server.sendto(video(seq), upstream)
        self.server.sendto(PLI, upstream)
        client.sendto(VIDEO, self.address)
        self.assertEqual(self.server.recvfrom(65535), (VIDEO, upstream))
        received = {client.recvfrom(65535)[0] for _ in range(9)}
        elapsed = time.monotonic() - start
        self.assertEqual(received, {PLI, *(video(seq) for seq in range(8))})
        self.assertGreater(elapsed, 0.12)
        self.assertLess(elapsed, 0.60)  # allow host scheduling variation
        stats = self.command(b"stats")["current"]
        self.assertEqual(stats["down"]["delayed"], 8)
        self.assertEqual(stats["up"]["delayed"], 0)

    def test_rate_paces_selected_rtp_and_bounds_backlog(self):
        client, upstream = self.open_peer()
        self.assertEqual(self.command(b"mode rate down 80")["event"], "mode")
        # 500-byte packets take 50 ms each: two fill the 100 ms budget, not 15.
        packets = [video(seq) + bytes(500 - len(VIDEO)) for seq in range(15)]
        start = time.monotonic()
        for packet in packets:
            self.server.sendto(packet, upstream)
        self.server.sendto(PLI, upstream)
        client.sendto(VIDEO, self.address)
        self.assertEqual(self.server.recvfrom(65535), (VIDEO, upstream))
        self.assertEqual(client.recvfrom(65535)[0], PLI)
        self.assertEqual(client.recvfrom(65535)[0], packets[0])
        self.assertGreater(time.monotonic() - start, 0.04)
        self.assertEqual(client.recvfrom(65535)[0], packets[1])
        self.assertGreater(time.monotonic() - start, 0.08)
        previous = self.command(b"mode none")["previous"]["down"]
        self.assertGreater(previous["dropped_queue"], 0)
        self.assertEqual(previous["delayed"], 2)
        self.assertEqual(previous["dropped_transition"], 0)
        self.assertEqual(previous["received"], previous["forwarded"] + previous["dropped_queue"]
                         + previous["dropped_transition"])
        self.assertFalse(select.select([client], [], [], 0.12)[0])

    def test_rate_rejects_stale_backlog_but_admits_an_idle_packet(self):
        client, upstream = self.open_peer()
        self.assertEqual(self.command(b"mode rate down 16")["event"], "mode")
        first = VIDEO + bytes(500 - len(VIDEO))
        second = video(1) + bytes(500 - len(VIDEO))
        self.server.sendto(first, upstream)
        self.server.sendto(second, upstream)
        self.server.sendto(PLI, upstream)
        self.assertEqual(client.recvfrom(65535)[0], PLI)
        snapshot = self.command(b"stats")["current"]["down"]
        self.assertEqual(snapshot["delayed"], 1)
        self.assertEqual(snapshot["dropped_queue"], 1)
        self.assertEqual(client.recvfrom(65535)[0], first)
        self.server.sendto(second, upstream)
        self.assertEqual(client.recvfrom(65535)[0], second)
        self.assertFalse(select.select([client], [], [], 0.05)[0])

    def test_stage_switch_discards_old_pending_datagrams(self):
        client, upstream = self.open_peer()
        self.assertEqual(self.command(b"mode jitter down 3000")["event"], "mode")
        self.server.sendto(VIDEO, upstream)  # First seed-43 sample delays ~116 ms.
        self.server.sendto(PLI, upstream)
        self.assertEqual(client.recvfrom(65535)[0], PLI)
        switch = self.command(b"mode none")
        previous, current = switch["previous"], switch["current"]
        self.assertEqual(previous["down"]["delayed"], 1)
        self.assertEqual(previous["down"]["dropped_transition"], 1)
        self.assertEqual(current["down"]["received"], 0)
        self.server.sendto(video(2), upstream)
        self.assertEqual(client.recvfrom(65535)[0], video(2))
        self.assertFalse(select.select([client], [], [], 0.18)[0])

    def test_outage_drops_all_traffic_then_resumes_without_reset(self):
        client, upstream = self.open_peer()
        change = self.command(b"mode outage")
        self.assertEqual(change["event"], "mode")
        current = change["current"]
        self.assertEqual(current["resume_ms"] - current["start_ms"], 1000)
        self.assertEqual(current["direction"], "both")
        start = time.monotonic()
        for packet in (VIDEO, PLI, b"PING\n"):
            client.sendto(packet, self.address)
            self.server.sendto(packet, upstream)
        time.sleep(0.20)
        self.assertFalse(select.select([client, self.server], [], [], 0)[0])
        before = self.command(b"stats")["current"]
        for direction in ("up", "down"):
            self.assertEqual(before[direction]["dropped_outage"], 3)
        time.sleep(max(0, 1.05 - (time.monotonic() - start)))
        client.sendto(b"PING resumed", self.address)
        self.server.sendto(PLI, upstream)
        self.assertEqual(self.server.recvfrom(65535), (b"PING resumed", upstream))
        self.assertEqual(client.recvfrom(65535), (PLI, self.address))
        after = self.command(b"stats")["current"]
        self.assertEqual(after["mode"], "outage")
        self.assertEqual(after["up"]["dropped_outage"], 3)
        self.assertEqual(after["down"]["forwarded"], 1)
        self.assertGreaterEqual(after["elapsed_ms"], 1000)

    def test_video_drop_budget_excludes_audio_and_feedback(self):
        client, upstream = self.open_peer()
        for count in (1, 5):
            self.assertEqual(self.command(f"mode drop-video down {count}".encode())["event"], "mode")
            for seq in range(count + 1):
                for packet in (video(seq), AUDIO, PLI):
                    self.server.sendto(packet, upstream)
            self.server.sendto(b"end-down", upstream)
            client.sendto(VIDEO, self.address)
            self.assertEqual(self.server.recvfrom(65535), (VIDEO, upstream))
            self.assertEqual(self.receive_until(client, b"end-down"),
                             [AUDIO, PLI] * count + [video(count), AUDIO, PLI])
            stats = self.command(b"stats")["current"]
            self.assertEqual(stats["value"], count)
            self.assertEqual(stats["down"]["dropped_video"], count)
            self.assertEqual(stats["up"]["dropped_video"], 0)

    def test_unread_stdout_does_not_pause_udp(self):
        client, upstream = self.open_peer()
        # Exceed the Linux pipe capacity without depending on its configured size.
        self.stdin.write(b"stats\n" * 512)
        time.sleep(0.15)
        client.sendto(b"PING amid control queries\n", self.address)
        self.assertEqual(self.server.recvfrom(65535), (b"PING amid control queries\n", upstream))
        self.stdin.close()
        self.assertEqual(self.process.wait(timeout=2), 0)

    def test_mapping_limit_does_not_displace_existing_peers(self):
        peers = [self.open_peer() for _ in range(8)]
        self.assertEqual(len({upstream for _, upstream in peers}), 8)
        ninth = self.udp_socket()
        ninth.sendto(b"unknown endpoint", self.address)
        self.assertFalse(select.select([self.server], [], [], 0.05)[0])
        for client, upstream in peers:
            client.sendto(b"PING\n", self.address)
            self.assertEqual(self.server.recvfrom(65535), (b"PING\n", upstream))
        full = self.command(b"stats")["current"]
        self.assertEqual(full["up"]["dropped_mapping"], 1)
        self.assertEqual((full["sources"], full["capacity"]), (8, 8))

    def test_delayed_datagram_heap_has_a_hard_packet_limit(self):
        client, upstream = self.open_peer()
        self.assertEqual(self.command(b"mode jitter up 60000")["event"], "mode")
        fences = 70
        for batch in range(fences):
            for seq in range(16):
                client.sendto(video(16 * batch + seq), self.address)
            client.sendto(b"PING\n", self.address)
            self.receive_until(self.server, b"PING\n")
        previous = self.command(b"mode none")["previous"]["up"]
        self.assertEqual(previous["received"], fences * 17)
        self.assertGreater(previous["dropped_queue"], 0)
        self.assertGreater(previous["dropped_transition"], 0)
        self.assertLessEqual(previous["dropped_transition"], 1024)
        self.assertEqual(previous["received"], previous["forwarded"] + previous["dropped_queue"]
                         + previous["dropped_transition"])
        self.assertEqual(self.command(b"stats")["current"]["up"]["forwarded"], 0)
        client.sendto(VIDEO, self.address)
        self.assertEqual(self.server.recvfrom(65535), (VIDEO, upstream))

    def test_zero_loss_separate_address_mappings(self):
        left, left_upstream = self.open_peer()
        right, right_upstream = self.open_peer()
        self.assertNotEqual(left_upstream, right_upstream)
        for client, upstream in ((left, left_upstream), (right, right_upstream)):
            client.sendto(b"PING\n", self.address)
            self.assertEqual(self.server.recvfrom(65535), (b"PING\n", upstream))
        self.server.sendto(b"left only", left_upstream)
        self.server.sendto(b"right only", right_upstream)
        self.assertEqual(left.recvfrom(65535), (b"left only", self.address))
        self.assertEqual(right.recvfrom(65535), (b"right only", self.address))


if __name__ == "__main__":
    unittest.main()
