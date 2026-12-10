"""Checks an installed wheel in the interpreter that runs this: cibuildwheel's
test command, run in every interpreter a wheel is built for.

    python tests/wheel_check.py

It checks that the extension is the installed one and exports nothing but
its init function, that it links no gRPC, protobuf or OpenSSL of the
machine's, that the CPU profiler can read this interpreter's stacks, and that
the agent starts and stops. Then it runs the conformance suite against the
installed wheel, when its test requirements can be installed from wheels
(grpcio may not have one yet for a new Python or platform).
"""

from __future__ import annotations

import os
import platform
import shutil
import subprocess
import sys
import sysconfig
from pathlib import Path

HERE = Path(__file__).resolve().parent
TEST_REQUIREMENTS = ["pytest>=8", "grpcio>=1.60", "grpcio-tools>=1.60", "protobuf>=4.25",
                     "opentelemetry-sdk>=1.20"]
# The suite takes about two minutes: past this, it hangs.
SUITE_TIMEOUT = 20 * 60


def check(ok: bool, what: str) -> None:
    print(("ok    " if ok else "FAIL  ") + what, flush=True)
    if not ok:
        sys.exit(1)


def exported(path: str) -> list[str] | None:
    nm = shutil.which("nm")
    if nm is None:
        return None
    args = [nm, "-gU", path] if sys.platform == "darwin" else [nm, "-D", "--defined-only", path]
    out = subprocess.run(args, capture_output=True, text=True)
    if out.returncode != 0:
        return None
    return sorted(line.split()[-1] for line in out.stdout.splitlines() if line.strip())


def linked(path: str) -> list[str] | None:
    if sys.platform == "darwin":
        tool = shutil.which("otool")
        args = [tool, "-L", path] if tool else None
    else:
        tool = shutil.which("ldd")
        args = [tool, path] if tool else None
    if args is None:
        return None
    out = subprocess.run(args, capture_output=True, text=True)
    return out.stdout.splitlines()[1:] if sys.platform == "darwin" else out.stdout.splitlines()


def main() -> None:
    print(f"python {platform.python_version()} on {platform.platform()}", flush=True)
    import _nsolid
    import nsolid

    site = Path(sysconfig.get_paths()["platlib"]).resolve()
    so = Path(_nsolid.__file__).resolve()
    check(so.parent == site, f"_nsolid is the installed one: {so}")
    check(Path(nsolid.__file__).resolve().is_relative_to(site), "nsolid is the installed one")

    symbols = exported(str(so))
    if symbols is None:
        print("skip  exported symbols: no nm", flush=True)
    else:
        want = ["_PyInit__nsolid"] if sys.platform == "darwin" else ["PyInit__nsolid"]
        check(symbols == want, f"exports only its init function: {symbols[:5]}")

    libs = linked(str(so))
    if libs is None:
        print("skip  linked libraries: no ldd or otool", flush=True)
    else:
        bad = [line.strip() for line in libs
               if any(k in line for k in ("grpc", "protobuf", "absl", "libssl", "libcrypto",
                                          "systemd", "libz.", "cares", "re2"))]
        check(not bad, f"links none of the machine's gRPC, protobuf or OpenSSL: {bad}")

    stacks = _nsolid._sample_stacks()
    here = [f for frames in stacks.values() for f in frames if f[0] == "main"]
    check(bool(here), "the CPU profiler reads this interpreter's stacks")

    agent_id = nsolid.start(grpc="127.0.0.1:9", grpcInsecure=True)  # nothing listens
    check(isinstance(agent_id, str) and len(agent_id) == 40, f"the agent starts: {agent_id}")
    status = nsolid.status()
    check(status is not None and status["connected"] is False, "and isn't connected")
    nsolid.stop()
    check(nsolid.status() is None, "the agent stops")

    if os.environ.get("NSOLID_WHEEL_CHECK_SUITE", "1") == "0":
        return
    install = subprocess.run(
        [sys.executable, "-m", "pip", "install", "--quiet", "--only-binary", ":all:",
         *TEST_REQUIREMENTS], capture_output=True, text=True)
    if install.returncode != 0:
        print("skip  the conformance suite: its requirements have no wheel here:\n"
              + install.stderr.strip()[-2000:], flush=True)
        return
    env = {k: v for k, v in os.environ.items() if not k.startswith("NSOLID_")}
    # Unbuffered: the log shows how far the suite got, and a test that hangs
    # prints its stack (faulthandler_timeout in pyproject.toml) before the
    # suite is stopped.
    env["PYTHONUNBUFFERED"] = "1"
    try:
        suite = subprocess.run(
            [sys.executable, "-m", "pytest", "-q", "-p", "no:cacheprovider", str(HERE)],
            cwd=str(HERE.parent), env=env, timeout=SUITE_TIMEOUT)
    except subprocess.TimeoutExpired:
        check(False, f"the conformance suite finishes in {SUITE_TIMEOUT // 60} minutes")
    check(suite.returncode == 0, "the conformance suite against the installed wheel")


if __name__ == "__main__":
    main()
