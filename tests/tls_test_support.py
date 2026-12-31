"""Ephemeral TLS certificate material for StreamRelay tests.

No certificate or private key is checked into the repository. The helper uses
the system OpenSSL CLI in a temporary directory and removes all material when
the context exits.
"""

from __future__ import annotations

import subprocess
import tempfile
from contextlib import contextmanager
from pathlib import Path
from typing import Iterator


def _run(*args: str) -> None:
    subprocess.run(args, check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)


class TestCertificates:
    def __init__(self, directory: Path) -> None:
        self.directory = directory
        self.ca_key = directory / "ca.key"
        self.ca_cert = directory / "ca.pem"
        self.server_key = directory / "server.key"
        self.server_csr = directory / "server.csr"
        self.server_cert = directory / "server.pem"
        self.expired_cert = directory / "expired.pem"
        self.wrong_san_cert = directory / "wrong-san.pem"
        self.wrong_san_key = directory / "wrong-san.key"

    def _make_server_cert(self, key: Path, csr: Path, cert: Path,
                          common_name: str, san: str, days: int) -> None:
        ext = self.directory / f"{cert.stem}.ext"
        ext.write_text(f"basicConstraints=CA:FALSE\nsubjectAltName={san}\n",
                       encoding="ascii")
        _run("openssl", "genrsa", "-out", str(key), "2048")
        _run("openssl", "req", "-new", "-key", str(key), "-out", str(csr),
             "-subj", f"/CN={common_name}")
        _run("openssl", "x509", "-req", "-in", str(csr), "-CA", str(self.ca_cert),
             "-CAkey", str(self.ca_key), "-CAcreateserial", "-out", str(cert),
             "-days", str(days), "-sha256", "-extfile", str(ext))

    @classmethod
    def create(cls, directory: Path) -> "TestCertificates":
        certs = cls(directory)
        _run("openssl", "genrsa", "-out", str(certs.ca_key), "2048")
        _run("openssl", "req", "-x509", "-new", "-nodes", "-key", str(certs.ca_key),
             "-sha256", "-days", "2", "-out", str(certs.ca_cert),
             "-subj", "/CN=StreamRelay Test CA")
        certs._make_server_cert(certs.server_key, certs.server_csr, certs.server_cert,
                                "origin.test", "DNS:origin.test,IP:127.0.0.1", 2)
        certs._make_server_cert(certs.wrong_san_key, directory / "wrong-san.csr",
                                certs.wrong_san_cert, "wrong.test", "DNS:wrong.test", 2)
        certs._make_server_cert(directory / "expired.key", directory / "expired.csr",
                                certs.expired_cert, "origin.test",
                                "DNS:origin.test,IP:127.0.0.1", 0)
        return certs


@contextmanager
def temporary_test_certificates() -> Iterator[TestCertificates]:
    with tempfile.TemporaryDirectory(prefix="streamrelay-tls-") as directory:
        yield TestCertificates.create(Path(directory))
