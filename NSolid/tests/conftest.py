import json
import os
import signal
import subprocess
import sys
import textwrap
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))

from mock_console import MockConsole  # noqa: E402


@pytest.fixture
def console():
    c = MockConsole()
    yield c
    c.stop()


class Agent:
    """A Python process with the agent, connected to the mock Console."""

    def __init__(self, console: MockConsole, argv: list[str], env: dict[str, str],
                 cwd: str | None = None):
        self.console = console
        full_env = console.env(NSOLID_INTERVAL="200", NSOLID_APPNAME="conformance")
        full_env.update(env)
        full_env = {k: v for k, v in full_env.items() if v is not None}
        # Against a build tree instead of an installed wheel: nsolid-run's
        # sitecustomize starts the agent, as nsolid.pth would.
        if extra := os.environ.get("NSOLID_TEST_PYTHONPATH"):
            run = str(Path(__file__).resolve().parents[1] / "python" / "nsolid" / "_run")
            full_env["PYTHONPATH"] = os.pathsep.join(
                filter(None, [run, extra, full_env.get("PYTHONPATH")]))
        # A process group of its own: what it forks goes with it.
        self.proc = subprocess.Popen(
            argv, env=full_env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.PIPE, text=True, cwd=cwd, process_group=0,
        )
        self._session = None

    @property
    def pid(self) -> int:
        return self.proc.pid

    def session(self, timeout: float = 10):
        if self._session is None:
            self._session = self.console.wait_session(timeout)
        return self._session

    def finish(self, timeout: float = 15, stdin: str = "") -> tuple[int, str, str]:
        timeout *= MockConsole.slow
        try:
            out, err = self.proc.communicate(stdin, timeout=timeout)
        except subprocess.TimeoutExpired:
            # The process, or one it forked, still holds the pipes.
            raise AssertionError(f"not done in {timeout} s; still running: "
                                 f"{running_in_group(self.proc.pid)}") from None
        return self.proc.returncode, out, err

    def kill(self) -> None:
        """Kills the process and what it forked: a process left over keeps
        the pipes open, and reading them to the end would never end."""
        # Until it is reaped, the group's id can't be anyone else's.
        if self.proc.returncode is None:
            try:
                os.killpg(self.proc.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
        try:
            self.proc.communicate(timeout=10)
        except subprocess.TimeoutExpired:
            pass  # held by a process that left the group


def running_in_group(pgid: int) -> list[str]:
    """The processes in a process group, each with its threads' names and
    what they wait in, from /proc: what a test that hangs waits for."""
    out = []
    try:
        pids = [p for p in os.listdir("/proc") if p.isdigit()]
    except OSError:
        return out
    for pid in pids:
        try:
            with open(f"/proc/{pid}/stat") as f:
                stat = f.read()
            # "pid (comm) state ppid pgrp ...": comm may hold anything.
            state, ppid, pgrp = stat[stat.rindex(")") + 2:].split()[:3]
            if int(pgrp) != pgid:
                continue
            threads = []
            for tid in sorted(os.listdir(f"/proc/{pid}/task"), key=int):
                with open(f"/proc/{pid}/task/{tid}/comm") as f:
                    name = f.read().strip()
                with open(f"/proc/{pid}/task/{tid}/wchan") as f:
                    wchan = f.read().strip()
                threads.append(f"{name} in {wchan or '?'}")
            out.append(f"{pid} (parent {ppid}, {state}): {'; '.join(threads)}")
        except (OSError, ValueError):
            continue
    return out


# The interpreter the processes under test run: pytest's own, unless
# NSOLID_TEST_PYTHON names another (one without grpcio, such as a debug build
# of NodeSource's CPython, with NSOLID_TEST_PYTHONPATH at a build of the agent).
PYTHON = os.environ.get("NSOLID_TEST_PYTHON") or sys.executable


def _describe() -> dict:
    code = ("import json, sys, sysconfig; print(json.dumps({'executable': sys.executable, "
            "'version': list(sys.version_info[:3]), "
            "'free_threaded': bool(sysconfig.get_config_var('Py_GIL_DISABLED')), "
            "'tsan': '--with-thread-sanitizer' in (sysconfig.get_config_var('CONFIG_ARGS') or '')"
            "}))")
    return json.loads(subprocess.check_output([PYTHON, "-I", "-c", code], text=True))


# What the interpreter under test says about itself.
TARGET = _describe()
# ThreadSanitizer runs Python several times slower: the mock Console's waits
# and the windows tests ask for stretch by this much.
SLOW = 5 if TARGET["tsan"] else 1
MockConsole.slow = SLOW


@pytest.fixture(scope="session")
def runtime() -> dict:
    return TARGET

# Waits until the test writes a line, then exits: the agent stays up meanwhile.
WAIT = "import sys; sys.stdin.readline()"


@pytest.fixture
def agent(console):
    started: list[Agent] = []

    def start(code: str = WAIT, args: list[str] | None = None, script: str | None = None,
              cwd: str | None = None, using: MockConsole | None = None,
              argv: list[str] | None = None, **env: str) -> Agent:
        """A process running code with -c, or a script, or argv as it is; env
        adds variables (None removes). using: another Console than the console
        fixture."""
        if argv is None:
            argv = [PYTHON, *(args or [])]
            argv += [script] if script else ["-c", textwrap.dedent(code)]
        a = Agent(using or console, argv, env, cwd)
        started.append(a)
        return a

    yield start
    for a in started:
        a.kill()
