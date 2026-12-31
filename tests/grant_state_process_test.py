"""Process-level ticket persistence and renewal lifecycle smoke test."""

from __future__ import annotations

import json
import os
import re
import selectors
import signal
import socket
import subprocess
import tempfile
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path


SERVER = os.environ.get("STREAMRELAY_SERVER") or __import__("sys").argv[1]
HOST = "127.0.0.1"
CONTROL_TOKEN = "control-secret"
STREAM_KEY = "__defaultVhost__/live/process"
TOKENS = {
    "publish": "process-publish-secret",
    "watch": "process-watch-secret",
    "relay": "process-relay-secret",
    "rtc_publish": "process-rtc-publish-secret",
    "rtc_listen": "process-rtc-listen-secret",
}


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind((HOST, 0))
        return sock.getsockname()[1]


def wait_ready(process: subprocess.Popen[bytes]) -> None:
    with selectors.DefaultSelector() as selector:
        selector.register(process.stdout, selectors.EVENT_READ)
        if not selector.select(timeout=5):
            raise AssertionError("server did not print READY")
    line = process.stdout.readline()
    if not re.fullmatch(rb"READY rtmp://127\.0\.0\.1:\d+ http://127\.0\.0\.1:\d+\n", line):
        raise AssertionError(f"unexpected READY line {line!r}")


def control(port: int, method: str, path: str, fields: dict[str, str] | None = None):
    data = None
    headers = {"X-Control-Token": CONTROL_TOKEN}
    if fields is not None:
        data = urllib.parse.urlencode(fields).encode("ascii")
        headers["Content-Type"] = "application/x-www-form-urlencoded"
    request = urllib.request.Request(
        f"http://{HOST}:{port}{path}", data=data, headers=headers, method=method)
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    try:
        with opener.open(request, timeout=3) as response:
            return response.status, json.loads(response.read().decode("utf-8"))
    except urllib.error.HTTPError as error:
        body = error.read().decode("utf-8", "replace")
        try:
            body = json.loads(body)
        except json.JSONDecodeError:
            pass
        return error.code, body
    finally:
        opener.close()


def start(state_path: Path, control_port: int) -> subprocess.Popen[bytes]:
    process = subprocess.Popen(
        [SERVER, "--rtmp", "--port", "0", "--http-port", "0", "--workers", "1",
         "--control-port", str(control_port), "--control-token", CONTROL_TOKEN,
         "--grant-state", str(state_path)],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, bufsize=0)
    try:
        wait_ready(process)
    except BaseException:
        if process.poll() is None:
            process.kill()
        process.wait(timeout=5)
        raise
    return process


def stop(process: subprocess.Popen[bytes]) -> bytes:
    if process.poll() is None:
        process.send_signal(signal.SIGTERM)
    _, stderr = process.communicate(timeout=5)
    return stderr


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="streamrelay-grants-") as directory:
        state_path = Path(directory) / "grants.state"
        state_path.write_text(
            "STREAMRELAY_GRANTS_V1\nCOUNT 0\nCHECKSUM "
            "f1c5ef260f07188b000ee943320bccb22c8af47c91f45fba6793ebc46b0e94e0\n",
            encoding="ascii")
        state_path.chmod(0o600)
        control_port = free_port()
        process = start(state_path, control_port)
        try:
            expiry = str(int(time.time() * 1000) + 120000)
            for purpose, token in TOKENS.items():
                status, body = control(control_port, "POST", "/control/v1/grants", {
                    "token": token, "stream_key": STREAM_KEY, "purpose": purpose,
                    "expires_at_ms": expiry,
                })
                if status != 200 or body.get("ok") is not True:
                    raise AssertionError((purpose, status, body))
            status, body = control(control_port, "POST", "/control/v1/grants/renew", {
                "token": TOKENS["relay"],
                "expires_at_ms": str(int(time.time() * 1000) + 240000),
            })
            if status != 200 or body.get("ok") is not True:
                raise AssertionError(("renew", status, body))
            status, body = control(control_port, "POST", "/control/v1/grants/revoke",
                                   {"token": TOKENS["watch"]})
            if status != 200 or body.get("ok") is not True:
                raise AssertionError(("revoke", status, body))
        finally:
            stop(process)

        persisted = state_path.read_text(encoding="ascii")
        for token in TOKENS.values():
            if token in persisted:
                raise AssertionError("raw ticket leaked into state file")
        if "STREAMRELAY_GRANTS_V1" not in persisted or not state_path.exists():
            raise AssertionError("missing grant state file")

        # Kill during a control request. The next startup must still accept either
        # the old committed state or the fully committed new record, never a torn file.
        process = start(state_path, control_port)
        crash_request = urllib.parse.urlencode({
            "token": "crash-window-secret", "stream_key": STREAM_KEY,
            "purpose": "watch", "expires_at_ms": str(int(time.time() * 1000) + 120000),
        }).encode("ascii")
        with socket.create_connection((HOST, control_port), timeout=3) as sock:
            sock.sendall(
                b"POST /control/v1/grants HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                b"X-Control-Token: " + CONTROL_TOKEN.encode("ascii") +
                b"\r\nContent-Length: " + str(len(crash_request)).encode("ascii") +
                b"\r\nContent-Type: application/x-www-form-urlencoded\r\n\r\n" + crash_request)
            process.kill()
        process.wait(timeout=5)

        process = start(state_path, control_port)
        try:
            status, stats = control(control_port, "GET", "/control/v1/grants/stats")
            if status != 200 or stats["active"] not in (4, 5) or stats["revoked"] != 1:
                raise AssertionError(("stats", status, stats))
            status, body = control(control_port, "POST", "/control/v1/grants/renew", {
                "token": TOKENS["watch"],
                "expires_at_ms": str(int(time.time() * 1000) + 300000),
            })
            if status != 403:
                raise AssertionError(("revoked renewal", status, body))
            status, body = control(control_port, "POST", "/control/v1/grants/renew", {
                "token": TOKENS["relay"],
                "expires_at_ms": str(int(time.time() * 1000) + 360000),
            })
            if status != 200 or body.get("ok") is not True:
                raise AssertionError(("restored renewal", status, body))
        finally:
            stop(process)

        state_path.write_text("STREAMRELAY_GRANTS_V1\nCOUNT 1\ntruncated", encoding="ascii")
        broken = subprocess.run(
            [SERVER, "--rtmp", "--port", "0", "--http-port", "0", "--control-port",
             str(free_port()), "--control-token", CONTROL_TOKEN, "--grant-state", str(state_path)],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=5, check=False)
        if broken.returncode == 0 or b"START_FAILED" not in broken.stderr:
            raise AssertionError(f"corrupt state did not fail fast: {broken.returncode} {broken.stderr!r}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
