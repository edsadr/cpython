"""A throwaway certificate authority for TLS tests, made with the openssl CLI."""

from __future__ import annotations

import shutil
import subprocess
from pathlib import Path


class Pki:
    """Keys and certificates under one directory, signed by one test CA."""

    def __init__(self, root: Path):
        if shutil.which("openssl") is None:
            raise RuntimeError("the openssl command isn't installed")
        self.root = root
        root.mkdir(parents=True, exist_ok=True)
        self.ca_key, self.ca = root / "ca.key", root / "ca.pem"
        self._openssl(
            "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256", "-nodes",
            "-keyout", self.ca_key, "-out", self.ca, "-days", "2", "-subj", "/CN=nsolid-test-ca",
            "-addext", "basicConstraints=critical,CA:TRUE",
            "-addext", "keyUsage=critical,keyCertSign,cRLSign")

    def issue(self, name: str, *, server: bool = False,
              san: str = "IP:127.0.0.1") -> tuple[Path, Path]:
        """A key and a certificate with common name `name`; returns (key, cert)."""
        key, csr, cert = (self.root / f"{name}.{ext}" for ext in ("key", "csr", "pem"))
        ext = self.root / f"{name}.ext"
        usage = "serverAuth" if server else "clientAuth"
        lines = [f"extendedKeyUsage={usage}"] + ([f"subjectAltName={san}"] if server else [])
        ext.write_text("\n".join(lines) + "\n")
        self._openssl("req", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256", "-nodes",
                      "-keyout", key, "-out", csr, "-subj", f"/CN={name}")
        self._openssl("x509", "-req", "-in", csr, "-CA", self.ca, "-CAkey", self.ca_key,
                      "-CAcreateserial", "-out", cert, "-days", "2", "-extfile", ext)
        return key, cert

    @staticmethod
    def _openssl(*args: object) -> None:
        subprocess.run(["openssl", *map(str, args)], check=True, capture_output=True)
