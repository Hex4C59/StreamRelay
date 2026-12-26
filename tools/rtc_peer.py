#!/usr/bin/env python3
"""Minimal StreamRelay RTC test peer: HELLO handshake plus RFC 3550 RTP send/recv.

Usage:
  rtc_peer.py send <rtc://host:port/stream_key?token=...> [--count N] [--interval-ms M] [--ping-interval-ms P]
  rtc_peer.py recv <rtc://host:port/stream_key?token=...> [--count N] [--timeout-ms M] [--ping-interval-ms P]

--ping-interval-ms sends PING keepalives so a silent listener is not removed by the
server idle timeout; the server answers PONG.

This tool is for process and joint interop tests only; it is not a runtime dependency.
"""
import argparse
import socket
import struct
import sys
import time
import urllib.parse


def parse_url(url):
    parsed = urllib.parse.urlsplit(url)
    if parsed.scheme != "rtc" or not parsed.hostname or not parsed.port:
        raise SystemExit("rtc url must look like rtc://host:port/<stream_key>?token=<token>")
    stream_key = parsed.path.lstrip("/")
    token = urllib.parse.parse_qs(parsed.query).get("token", [""])[0]
    if not stream_key or not token:
        raise SystemExit("rtc url requires stream_key path and token query")
    return parsed.hostname, parsed.port, stream_key, token


def open_peer(url, role):
    host, port, stream_key, token = parse_url(url)
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(("127.0.0.1" if host.startswith("127.") else "", 0))
    sock.settimeout(2.0)
    sock.connect((host, port))
    sock.sendall(f"HELLO {stream_key} {token} {role}\n".encode())
    reply = sock.recv(256)
    if reply != b"HELLO_OK\n":
        sock.close()
        raise SystemExit(f"HELLO rejected: {reply!r}")
    return sock


def rtp_packet(seq, timestamp, payload_type=96, payload=b"\x01\x02\x03\x04"):
    header = struct.pack("!BBHII", 0x80, payload_type, seq & 0xFFFF, timestamp & 0xFFFFFFFF, 0xDEADBEEF)
    return header + payload


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("mode", choices=["send", "recv"])
    parser.add_argument("url")
    parser.add_argument("--count", type=int, default=5)
    parser.add_argument("--interval-ms", type=int, default=20)
    parser.add_argument("--timeout-ms", type=int, default=3000)
    parser.add_argument("--ping-interval-ms", type=int, default=0)
    args = parser.parse_args()
    ping_seconds = args.ping_interval_ms / 1000.0

    if args.mode == "send":
        sock = open_peer(args.url, "publish")
        try:
            last_ping = time.monotonic()
            for i in range(args.count):
                if ping_seconds > 0 and time.monotonic() - last_ping >= ping_seconds:
                    sock.sendall(b"PING\n")
                    last_ping = time.monotonic()
                sock.sendall(rtp_packet(i + 1, 1000 + i * 3000))
                if args.interval_ms:
                    time.sleep(args.interval_ms / 1000.0)
            print(f"SENT {args.count}", flush=True)
            time.sleep(0.2)
        finally:
            sock.close()
        return

    sock = open_peer(args.url, "listen")
    received = 0
    deadline = time.monotonic() + args.timeout_ms / 1000.0
    last_ping = time.monotonic()
    try:
        while received < args.count:
            now = time.monotonic()
            if ping_seconds > 0 and now - last_ping >= ping_seconds:
                sock.sendall(b"PING\n")
                last_ping = now
            remaining = deadline - now
            if remaining <= 0:
                break
            if ping_seconds > 0:
                until_ping = ping_seconds - (time.monotonic() - last_ping)
                remaining = min(remaining, max(until_ping, 0.01))
            sock.settimeout(remaining)
            try:
                data = sock.recv(2048)
            except socket.timeout:
                if ping_seconds > 0 and deadline - time.monotonic() > 0:
                    continue
                break
            if len(data) >= 12 and data[0] >> 6 == 2 and (data[1] & 0x7F) in (96, 97):
                received += 1
    finally:
        sock.close()
    print(f"RECEIVED {received}", flush=True)
    if received < args.count:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
