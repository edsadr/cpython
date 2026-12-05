"""Mirrors N|Solid's test/agents/test-grpc-basic.mjs and test-grpc-info.mjs."""

import os
import socket
import sys
import time


def test_connects_with_its_identity(console, agent, runtime):
    a = agent()
    s = a.session()
    assert len(s.agent_id) == 40 and all(c in "0123456789abcdef" for c in s.agent_id)
    version = ".".join(map(str, runtime["version"]))
    assert s.metadata["nsolid-version"].startswith(f"cpython-v{version}")
    assert "-nsolid-v" in s.metadata["nsolid-version"]


def test_info(console, agent, runtime):
    a = agent(NSOLID_TAGS="red, blue", NSOLID_ENV="staging")
    s = a.session()
    info = console.reply(s, "info", "ExportInfo")
    body = info.message.body
    assert info.agent_id == s.agent_id
    assert body.id == s.agent_id
    assert body.app == "conformance"
    assert body.pid == a.pid
    assert list(body.tags) == ["red", "blue"]
    assert body.nodeEnv == "staging"
    assert body.runtimeName == "cpython"
    assert body.runtimeVersion.startswith(".".join(map(str, runtime["version"])))
    assert body.versions["python"] == body.runtimeVersion
    assert "nsolid" in body.versions and "node" not in body.versions
    assert body.execPath == runtime["executable"]
    assert body.main == "-c"
    assert body.hostname == socket.gethostname()
    assert body.platform == sys.platform
    assert body.cpuCores == os.cpu_count()
    assert body.totalMem > 0
    assert body.processStart > 0
    assert body.arch in ("x64", "arm64")
    assert info.message.common.command == "info"
    assert info.message.common.recorded.seconds > 0


def test_every_command_is_acknowledged(console, agent):
    a = agent()
    s = a.session()
    console.reply(s, "info", "ExportInfo")
    console.command(s, "no_such_command")
    console.reply(s, "info", "ExportInfo")
    # Acks come back on the command stream and replies by unary calls, so the
    # last ack can arrive just after the last reply.
    deadline = time.monotonic() + 5
    while s.acks < 3 and time.monotonic() < deadline:
        time.sleep(0.01)
    assert s.acks == 3


def test_app_and_tags_from_pyproject(console, agent, tmp_path):
    (tmp_path / "pyproject.toml").write_text(
        '[project]\nname = "from-pyproject"\nversion = "2.4.1"\n\n'
        '[tool.nsolid]\ntags = ["pp"]\n'
    )
    script = tmp_path / "app.py"
    script.write_text("import sys; sys.stdin.readline()\n")
    a = agent(script=str(script), NSOLID_APPNAME=None, NSOLID_HOSTNAME="box-1")
    body = console.reply(a.session(), "info", "ExportInfo").message.body
    assert body.app == "from-pyproject"
    assert body.appVersion == "2.4.1"
    assert list(body.tags) == ["pp"]
    assert body.hostname == "box-1"
    assert body.main == str(script)


def test_app_defaults_to_the_script_name(console, agent, tmp_path):
    script = tmp_path / "worker.py"
    script.write_text("import sys; sys.stdin.readline()\n")
    a = agent(script=str(script), NSOLID_APPNAME=None)
    assert console.reply(a.session(), "info", "ExportInfo").message.body.app == "worker"
