"""Mirrors N|Solid's test/agents/test-grpc-source-code.mjs."""

LOADED = "import sys, loaded_mod; print('loaded', flush=True); sys.stdin.readline()"


def loaded(a):
    assert a.proc.stdout.readline().strip() == "loaded"
    return a


def module(tmp_path):
    path = tmp_path / "loaded_mod.py"
    path.write_text("ANSWER = 42\n")
    return path


def test_source_of_a_loaded_module(console, agent, tmp_path):
    path = module(tmp_path)
    a = loaded(agent(code=LOADED, PYTHONPATH=str(tmp_path)))
    reply = console.reply(a.session(), "source_code", "ExportSourceCode",
                          source_code={"path": str(path), "thread_id": 0})
    assert not reply.message.common.HasField("error")
    assert reply.message.path == str(path)
    assert reply.message.code == path.read_bytes()


def test_only_loaded_python_sources(console, agent, tmp_path):
    secret = tmp_path / "secret.py"
    secret.write_text("password = 'x'\n")
    a = agent()
    s = a.session()
    for path in (str(secret), "/etc/passwd"):
        reply = console.reply(s, "source_code", "ExportSourceCode", source_code={"path": path})
        assert reply.message.common.error.code == 404
        assert reply.message.code == b""


def test_disabled(console, agent, tmp_path):
    path = module(tmp_path)
    a = loaded(agent(code=LOADED, PYTHONPATH=str(tmp_path), NSOLID_SOURCE_CODE_ENABLED="0"))
    reply = console.reply(a.session(), "source_code", "ExportSourceCode",
                          source_code={"path": str(path)})
    assert reply.message.common.error.code == 404
