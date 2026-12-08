"""No N|Solid counterpart: what a free-threaded build changes. Threads run
at once, so starting the agent must be safe from several; loading the agent
must leave the GIL off; and an extension that turns it on shows in the
metrics."""

import json
import shutil
import subprocess
import time

import pytest
from conftest import PYTHON, WAIT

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


# A single-phase extension that doesn't say it can run without the GIL:
# importing it turns the GIL on for good.
NEEDS_GIL = r"""
#include <Python.h>
static struct PyModuleDef def = {PyModuleDef_HEAD_INIT, "needs_gil", NULL, -1, NULL};
PyMODINIT_FUNC PyInit_needs_gil(void) { return PyModule_Create(&def); }
"""


def build_needs_gil(tmp_path):
    """The extension, built for the interpreter under test, or None without
    a C compiler."""
    code = ("import json, sysconfig; print(json.dumps([sysconfig.get_paths()['include'], "
            "sysconfig.get_config_var('EXT_SUFFIX')]))")
    include, suffix = json.loads(subprocess.check_output([PYTHON, "-c", code], text=True))
    cc = shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")
    if cc is None:
        return None
    src = tmp_path / "needs_gil.c"
    src.write_text(NEEDS_GIL)
    out = tmp_path / f"needs_gil{suffix}"
    r = subprocess.run([cc, "-shared", "-fPIC", "-I", include, str(src), "-o", str(out)],
                       capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    return out


def metric(event, name):
    for rm in event.message.resource_metrics:
        for sm in rm.scope_metrics:
            for m in sm.metrics:
                if m.name == name:
                    return m
    return None


def gil_enabled(event):
    m = metric(event, "cpython.gil.enabled")
    return None if m is None else m.gauge.data_points[0].as_int


def acquisitions(event):
    m = metric(event, "cpython.gil.acquisitions")
    return None if m is None else m.sum.data_points[0].as_int


def test_an_extension_that_turns_the_gil_on_shows_in_the_metrics(console, agent, runtime,
                                                                tmp_path):
    if not runtime["free_threaded"]:
        pytest.skip("this build has a GIL")
    if build_needs_gil(tmp_path) is None:
        pytest.skip("no C compiler")
    a = agent(f"""
        import sys, threading, _nsolid
        sys.path.insert(0, {str(tmp_path)!r})
        sys.stdin.readline()
        import needs_gil
        print(sys._is_gil_enabled(), _nsolid.hooks()["present"], flush=True)
        def spin():
            n = 0
            for _ in range(2_000_000): n += 1
        threads = [threading.Thread(target=spin) for _ in range(2)]
        for t in threads: t.start()
        for t in threads: t.join()
        """ + WAIT)
    s = a.session()
    off = console.wait_event("OtlpMetrics",
                             lambda e: e.agent_id == s.agent_id and gil_enabled(e) == 0)
    # With the GIL off there is nothing to count, on N|Solid's build too.
    assert acquisitions(off) is None
    a.proc.stdin.write("\n")
    a.proc.stdin.flush()
    enabled, hooks = a.proc.stdout.readline().split()
    assert enabled == "True"
    after = time.monotonic()
    console.wait_event("OtlpMetrics", lambda e: e.agent_id == s.agent_id and e.at > after and
                       gil_enabled(e) == 1)
    # N|Solid's build counts the GIL from when it is on.
    if hooks == "True":
        console.wait_event("OtlpMetrics", lambda e: e.agent_id == s.agent_id and
                           e.at > after and (acquisitions(e) or 0) > 0)
