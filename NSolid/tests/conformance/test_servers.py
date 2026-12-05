"""Forking servers. gunicorn forks its workers with os.fork(), so Python's
fork hooks run and each worker is an agent of its own, as each of N|Solid's
cluster workers is. uWSGI forks in C: only with --py-call-uwsgi-fork-hooks
do the hooks run; without, the agent is off in its workers."""

import os
import shutil
import signal
import socket
import subprocess
import time
import urllib.request
from pathlib import Path

import pytest
from conftest import PYTHON

APP = """
import logging, os

def app(environ, start_response):
    logging.getLogger("web").warning("served by %d", os.getpid())
    start_response("200 OK", [("Content-Type", "text/plain")])
    return [str(os.getpid()).encode()]

application = app  # uWSGI's name for it
"""


def importable(module: str) -> bool:
    env = dict(os.environ)
    if extra := os.environ.get("NSOLID_TEST_PYTHONPATH"):
        env["PYTHONPATH"] = extra
    return subprocess.run([PYTHON, "-c", f"import {module}"], env=env,
                          capture_output=True).returncode == 0


def free_port() -> int:
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def get(port: int, timeout: float = 10) -> int:
    deadline = time.monotonic() + timeout
    while True:
        try:
            with urllib.request.urlopen(f"http://127.0.0.1:{port}/", timeout=2) as r:
                return int(r.read())
        except OSError:
            if time.monotonic() > deadline:
                raise
            time.sleep(0.1)


def sessions_by_pid(console, count: int, timeout: float = 15) -> dict[int, str]:
    """Waits for count processes' agents: their pid -> agent id. A master
    that forks reconnects after each fork, with the same id: only its
    latest Command stream is open."""
    by_pid: dict[int, str] = {}
    deadline = time.monotonic() + timeout
    while len(by_pid) < count:
        assert time.monotonic() < deadline, f"agents seen: {by_pid}"
        latest = {s.agent_id: s for s in list(console.sessions) if not s.closed.is_set()}
        for agent_id, s in latest.items():
            if agent_id in by_pid.values():
                continue
            try:
                body = console.reply(s, "info", "ExportInfo", timeout=2).message.body
            except TimeoutError:
                continue  # closed meanwhile: its next stream is asked next time
            by_pid[body.pid] = agent_id
        time.sleep(0.1)
    return by_pid


def log_from(console, agent_id: str, text: str, timeout: float = 10):
    def has(e):
        return e.agent_id == agent_id and any(
            r.body.string_value == text for rl in e.message.resource_logs
            for sl in rl.scope_logs for r in sl.log_records)
    return console.wait_event("OtlpLogs", has, timeout)


@pytest.mark.skipif(not importable("gunicorn"), reason="needs gunicorn")
def test_gunicorn_workers_are_agents_of_their_own(console, agent, tmp_path):
    (tmp_path / "app.py").write_text(APP)
    port = free_port()
    a = agent(argv=[PYTHON, "-m", "gunicorn", "-w", "2", "-b", f"127.0.0.1:{port}",
                    "--chdir", str(tmp_path), "app:app"])
    worker = get(port)
    by_pid = sessions_by_pid(console, 3)
    assert a.pid in by_pid and worker in by_pid
    assert len(set(by_pid.values())) == 3
    log_from(console, by_pid[worker], f"served by {worker}")

    a.proc.send_signal(signal.SIGTERM)
    rc, _, err = a.finish()
    assert rc == 0, err
    for pid, agent_id in by_pid.items():
        console.wait_event("ExportExit", lambda e, i=agent_id: e.agent_id == i)


def uwsgi_argv(port: int, app: Path, *extra: str) -> list[str]:
    uwsgi = shutil.which("uwsgi", path=str(Path(PYTHON).parent))
    # The interpreter under test's environment: a venv's site-packages.
    prefix = subprocess.check_output(
        [PYTHON, "-c", "import sys; print(sys.prefix)"], text=True).strip()
    return [uwsgi, "--http-socket", f"127.0.0.1:{port}", "--master", "--processes", "2",
            "--wsgi-file", str(app), "--home", prefix, "--die-on-term",
            "--enable-threads", *extra]


needs_uwsgi = pytest.mark.skipif(
    shutil.which("uwsgi", path=str(Path(PYTHON).parent)) is None,
    reason="needs uWSGI beside the interpreter under test")


@needs_uwsgi
def test_uwsgi_workers_with_fork_hooks(console, agent, tmp_path):
    (tmp_path / "app.py").write_text(APP)
    port = free_port()
    a = agent(argv=uwsgi_argv(port, tmp_path / "app.py", "--py-call-uwsgi-fork-hooks"))
    worker = get(port)
    by_pid = sessions_by_pid(console, 3)
    assert a.pid in by_pid and worker in by_pid
    log_from(console, by_pid[worker], f"served by {worker}")
    a.proc.send_signal(signal.SIGTERM)
    rc, _, err = a.finish()
    assert "the agent is off" not in err and "terminate called" not in err


@needs_uwsgi
def test_uwsgi_workers_without_fork_hooks(console, agent, tmp_path):
    (tmp_path / "app.py").write_text(APP)
    port = free_port()
    a = agent(argv=uwsgi_argv(port, tmp_path / "app.py"))
    worker = get(port)
    assert worker != a.pid
    by_pid = sessions_by_pid(console, 1)
    assert list(by_pid) == [a.pid]  # the master's only
    time.sleep(1)
    assert {s.agent_id for s in console.sessions} == {by_pid[a.pid]}
    a.proc.send_signal(signal.SIGTERM)
    rc, _, err = a.finish(timeout=10)
    assert "the agent is off in this process" in err
    assert "--py-call-uwsgi-fork-hooks" in err
    assert "Fatal Python error" not in err and "terminate called" not in err


def test_a_fork_without_python_hooks(console, agent):
    # As uWSGI's: fork() straight from C, so Python's fork hooks never run.
    code = """
    import ctypes, json, os, sys, time
    import nsolid
    sys.stdin.readline()
    pid = ctypes.CDLL(None).fork()
    if pid == 0:
        t = time.monotonic()
        print(json.dumps({"child": nsolid.agent_id()}), flush=True)
        sys.exit(0)  # at once: no wait for a Console the copy can't reach
    _, status = os.waitpid(pid, 0)
    print(json.dumps({"parent": nsolid.agent_id(), "status": status}), flush=True)
    """
    a = agent(code)
    s = a.session()
    console.reply(s, "info", "ExportInfo")
    a.proc.stdin.write("\n")
    a.proc.stdin.flush()
    started = time.monotonic()
    rc, out, err = a.finish()
    assert rc == 0, err
    import json

    lines = [json.loads(line) for line in out.splitlines()]
    assert {"child": None} in lines
    parent = next(d for d in lines if "parent" in d)
    assert parent["parent"] == s.agent_id and parent["status"] == 0
    assert time.monotonic() - started < 5
    assert err.count("the agent is off in this process") == 1
    # The parent's agent goes on: its exit event, and only its.
    console.wait_event("ExportExit", lambda e: e.agent_id == s.agent_id)
    assert console.count("ExportExit") == 1
