"""Mirrors N|Solid's test/agents/test-grpc-basic.mjs (exit) and the exit,
exception and abort cases of its agent tests."""

import signal


def exit_of(console, a):
    s = a.session()
    console.reply(s, "info", "ExportInfo")  # connected
    return s


def test_normal_exit(console, agent):
    a = agent()
    s = exit_of(console, a)
    code, _, err = a.finish(stdin="\n")
    assert code == 0, err
    ev = console.wait_event("ExportExit", lambda e: e.agent_id == s.agent_id)
    assert ev.message.body.code == 0
    assert ev.message.body.signal == ""
    assert not ev.message.body.HasField("error")


def test_uncaught_exception(console, agent):
    a = agent(code="import sys; sys.stdin.readline(); raise ValueError('it broke')")
    s = exit_of(console, a)
    code, _, err = a.finish(stdin="\n")
    assert code == 1
    assert "ValueError: it broke" in err  # Python still prints it
    body = console.wait_event("ExportExit", lambda e: e.agent_id == s.agent_id).message.body
    assert body.code == 1
    assert body.error.message == "ValueError: it broke"
    assert "Traceback (most recent call last)" in body.error.stack
    assert 'File "<string>", line 1, in <module>' in body.error.stack


def test_keyboard_interrupt(console, agent):
    a = agent(code="import sys; sys.stdin.readline(); raise KeyboardInterrupt")
    s = exit_of(console, a)
    code, _, _ = a.finish(stdin="\n")
    assert code == -signal.SIGINT  # Python ends by SIGINT
    body = console.wait_event("ExportExit", lambda e: e.agent_id == s.agent_id).message.body
    assert body.signal == "SIGINT"
    assert body.code == signal.SIGINT


def test_exit_code(console, agent):
    a = agent(code="""
        import sys, _nsolid
        print(_nsolid.hooks()["present"], flush=True)
        sys.stdin.readline()
        sys.exit(3)
    """)
    s = exit_of(console, a)
    code, out, _ = a.finish(stdin="\n")
    assert code == 3
    body = console.wait_event("ExportExit", lambda e: e.agent_id == s.agent_id).message.body
    # Upstream CPython doesn't let the agent read the code; NodeSource's build does.
    assert body.code == (3 if out.strip() == "True" else 0)


def test_exit_without_a_console_doesnt_hang(console, agent):
    a = agent(NSOLID_GRPC="127.0.0.1:9")  # nothing listens
    code, _, _ = a.finish(stdin="\n", timeout=10)
    assert code == 0


def test_atexit_callbacks_run_first(console, agent):
    a = agent(code="""
        import atexit, sys
        atexit.register(lambda: print("app atexit", flush=True))
        sys.stdin.readline()
    """)
    exit_of(console, a)
    code, out, _ = a.finish(stdin="\n")
    assert code == 0 and "app atexit" in out
