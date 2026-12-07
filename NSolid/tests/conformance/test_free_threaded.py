"""No N|Solid counterpart: what a free-threaded build changes. Threads run
at once, so starting the agent must be safe from several, and loading the
agent must leave the GIL off."""

import pytest
from conftest import WAIT

STARTERS = """
import threading, nsolid
barrier = threading.Barrier(8)
ids = []

def starter():
    barrier.wait()
    ids.append(nsolid.start(grpc=ADDRESS, grpcInsecure=True))

threads = [threading.Thread(target=starter) for _ in range(8)]
for t in threads:
    t.start()
for t in threads:
    t.join()
import asyncio  # the loop watch, installed once
print(len(ids), len(set(ids)), flush=True)
"""


def test_threads_that_start_it_at_once_start_one_agent(console, agent):
    code = f"ADDRESS = {console.address!r}\n" + STARTERS + WAIT
    a = agent(code, NSOLID_GRPC=None, NSOLID_GRPC_INSECURE=None)
    a.session()
    rc, out, err = a.finish(stdin="\n")
    assert rc == 0, err
    assert out.split() == ["8", "1"], err
    assert "Traceback" not in err and "warning" not in err.lower(), err
    assert len(console.sessions) == 1


def test_the_gil_stays_off(console, agent, runtime):
    if not runtime["free_threaded"]:
        pytest.skip("this build has a GIL")
    a = agent("import sys, _nsolid; print(_nsolid.agent_id() is not None, sys._is_gil_enabled())"
              "\n" + WAIT)
    a.session()
    rc, out, err = a.finish(stdin="\n")
    assert rc == 0, err
    assert out.split() == ["True", "False"], err

