"""Compare a small, non-sensitive binary fixture with a local TCP echo."""
import argparse
from pathlib import Path
import socket


def check(port, sample, split):
    for name, parts in [
        ("single-byte", [sample[i:i+1] for i in range(len(sample))]),
        ("split", [sample[:split], sample[split:]]),
        ("double", [sample + sample]),
    ]:
        expected = b"".join(parts)
        with socket.create_connection(("127.0.0.1", port), timeout=3) as client:
            for part in parts:
                client.sendall(part)
            client.shutdown(socket.SHUT_WR)
            received = bytearray()
            while len(received) <= len(expected):
                chunk = client.recv(4096)
                if not chunk:
                    break
                received.extend(chunk)
        if received != expected:
            offset = next((i for i, (a, b) in enumerate(zip(expected, received))
                           if a != b), min(len(expected), len(received)))
            raise SystemExit(f"{name} mismatch at offset {offset}")
        print(f"{name} OK bytes={len(received)}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("port", type=int)
    parser.add_argument("file", type=Path)
    parser.add_argument("split", type=int)
    args = parser.parse_args()
    if not 1 <= args.split < args.file.stat().st_size <= 65536:
        parser.error("split must be inside the sample (maximum 64 KiB)")
    check(args.port, args.file.read_bytes(), args.split)
