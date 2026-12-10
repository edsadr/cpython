"""Forking servers (gunicorn, uWSGI) fork after the agent started. Mirrors
what N|Solid's cluster workers get: each process is its own agent."""

import json
import socket

from conftest import TARGET

FORK = """
    import json, os, sys, warnings
    import nsolid

    def say(**d):  # one write per line: parent and child share the pipe
        os.write(1, (json.dumps(d) + "\\n").encode())

    sys.stdin.readline()
    parent_id = nsolid.agent_id()
    with warnings.catch_warnings(record=True) as caught:
        warnings.simplefilter("always")
        pid = os.fork()
    if pid == 0:
        say(role="child", pid=os.getpid(), id=nsolid.agent_id())
        sys.stdin.readline()
        sys.exit(0)
    say(role="parent", pid=os.getpid(), id=nsolid.agent_id(), before=parent_id,
        warnings=[str(w.message) for w in caught])
    os.waitpid(pid, 0)
"""


def lines(a, n):
    out = {}
    for _ in range(n):
        d = json.loads(a.proc.stdout.readline())
        out[d["role"]] = d
    return out


def test_fork(console, agent):
    a = agent(code=FORK)
    first = a.session()
    console.reply(first, "info", "ExportInfo")
    a.proc.stdin.write("\n")
    a.proc.stdin.flush()
    seen = lines(a, 2)
    parent, child = seen["parent"], seen["child"]

    # No agent thread, nor gRPC's, runs across fork(): Python saw one thread.
    # ThreadSanitizer runs a thread of its own, which Python counts too.
    if not TARGET["tsan"]:
        assert not [w for w in parent["warnings"] if "multi-threaded" in w], parent["warnings"]
    assert parent["id"] == parent["before"] == first.agent_id
    assert child["id"] != parent["id"] and len(child["id"]) == 40

    # The parent reconnects with its id; the child connects as itself.
    console.wait_session(after=2)
    after = console.sessions[1:]
    mine = [s for s in after if s.agent_id == parent["id"]]
    theirs = [s for s in after if s.agent_id == child["id"]]
    assert mine and theirs
    assert console.reply(mine[0], "info", "ExportInfo").message.body.pid == parent["pid"]
    info = console.reply(theirs[0], "info", "ExportInfo").message.body
    assert info.pid == child["pid"]
    assert info.app == "conformance"

    a.proc.stdin.write("\n")
    a.proc.stdin.flush()
    code, _, err = a.finish()
    assert code == 0, err
    for agent_id in (parent["id"], child["id"]):
        body = console.wait_event("ExportExit", lambda e, i=agent_id: e.agent_id == i).message.body
        assert body.code == 0


def test_fork_before_connected(console, agent):
    """A fork while the agent is still connecting; the child exits at once."""
    a = agent(code="""
        import os
        for _ in range(5):
            pid = os.fork()
            if pid == 0:
                os._exit(7)
            assert os.waitpid(pid, 0)[1] >> 8 == 7
        print("forked", flush=True)
    """)
    code, out, err = a.finish()
    assert code == 0, err
    assert out.strip() == "forked"
    assert "N|Solid warning" not in err


def test_fork_while_console_silent(agent):
    """A Console that takes the connection and never answers: gRPC can't shut
    down while the attempt lasts (up to its 20 s timeout). fork() waits 2 s
    for it at most; a child forked with gRPC still running would hang in it,
    so it runs without the agent and says why."""
    with socket.create_server(("127.0.0.1", 0)) as silent:  # listens, never accepts
        a = agent(code="""
            import os, sys, time
            time.sleep(0.5)  # connecting
            started = time.monotonic()
            pid = os.fork()
            if pid == 0:
                sys.exit(7)
            took = time.monotonic() - started
            print(os.waitstatus_to_exitcode(os.waitpid(pid, 0)[1]), pid, round(took, 1), flush=True)
        """, NSOLID_GRPC=f"127.0.0.1:{silent.getsockname()[1]}")
        code, out, err = a.finish(timeout=30)
    assert code == 0, err
    status, pid, took = out.split()
    assert status == "7", err
    assert float(took) < 10, err
    off = [line for line in err.splitlines() if "agent is off" in line]
    assert all(f"(pid {pid}): it was forked while gRPC was still" in line for line in off), err
