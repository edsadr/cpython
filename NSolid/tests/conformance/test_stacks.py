"""No N|Solid counterpart: the stacks the CPU profiler reads, against the
interpreter's own sys._current_frames(). The test holds the GIL across both
reads, so no other thread moves between them. A free-threaded build has no
GIL to hold: there the busy thread is compared by its functions only."""

import os
import subprocess
import textwrap

from conftest import PYTHON

CHECK = textwrap.dedent("""\
    import sys, sysconfig, threading, time
    import _nsolid

    free_threaded = bool(sysconfig.get_config_var("Py_GIL_DISABLED"))

    def spín(ev):  # a 1-byte str
        def gen():
            yield ev.wait()
        for _ in gen():
            pass

    def 计算(ev):  # a 2-byte str
        spín(ev)

    def busy(stop):
        x = 0
        while not stop.is_set():
            x += 1

    async def coro(ev):
        ev.wait()

    def run_coro(ev):
        try:
            coro(ev).send(None)
        except StopIteration:
            pass

    ev, stop = threading.Event(), threading.Event()
    threads = [threading.Thread(target=计算, args=(ev,)),
               threading.Thread(target=busy, args=(stop,)),
               threading.Thread(target=run_coro, args=(ev,))]
    for t in threads:
        t.start()
    time.sleep(0.1)

    def frames(f):
        out = []
        while f is not None:
            out.append((f.f_code.co_qualname, f.f_code.co_filename, f.f_lineno))
            f = f.f_back
        return out

    def from_busy(stack):
        names = [(f[0], f[1]) for f in stack]
        return names[[n for n, _ in names].index("busy"):]

    me, spinning = threading.get_ident(), threads[1].ident
    try:
        for _ in range(100):
            got, want = _nsolid._sample_stacks(), sys._current_frames()
            ident = {t.native_id: t.ident for t in threading.enumerate()}
            got = {ident[n]: [tuple(f) for f in s] for n, s in got.items()}
            want = {i: frames(f) for i, f in want.items()}
            assert set(got) == set(want), (got, want)
            # The calling thread's own top line moves on: compare its callers' names.
            assert [f[0] for f in got[me]] == [f[0] for f in want[me]]
            for i in got:
                if i == me:
                    continue
                if free_threaded and i == spinning:
                    assert from_busy(got[i]) == from_busy(want[i]), (got[i], want[i])
                else:
                    assert got[i] == want[i], (got[i], want[i])
            time.sleep(0.002)
    finally:
        ev.set()
        stop.set()
        for t in threads:
            t.join()
    print("ok")
""")


def test_matches_current_frames(tmp_path):
    script = tmp_path / "check_stacks.py"
    script.write_text(CHECK, encoding="utf-8")
    env = dict(os.environ)
    if extra := env.get("NSOLID_TEST_PYTHONPATH"):
        env["PYTHONPATH"] = extra
    out = subprocess.run([PYTHON, str(script)], capture_output=True, text=True, env=env,
                         timeout=60)
    assert out.returncode == 0, out.stderr
    assert out.stdout.strip() == "ok"


# Eight threads in the same loop. A free-threaded build gives each its own
# copy of the bytecode to specialize: each frame's line must come from its
# own thread's copy.
LOAD = textwrap.dedent("""\
    import threading, time
    import _nsolid

    def hot(stop):
        x = 0
        while not stop.is_set():
            x += 1
            x ^= 3
        return x

    stop = threading.Event()
    threads = [threading.Thread(target=hot, args=(stop,)) for _ in range(8)]
    for t in threads:
        t.start()
    time.sleep(0.2)
    ids = {t.native_id for t in threads}
    lines = {6, 7, 8}
    seen = 0
    try:
        for _ in range(200):
            stacks = _nsolid._sample_stacks()
            assert ids <= set(stacks), (ids, set(stacks))
            for native_id in ids:
                frames = [f for f in stacks[native_id] if f[0] == "hot"]
                assert len(frames) == 1, stacks[native_id]
                assert frames[0][2] in lines, stacks[native_id]
                seen += 1
            time.sleep(0.001)
    finally:
        stop.set()
        for t in threads:
            t.join()
    print("ok", seen)
""")


def test_lines_under_eight_threads_of_load(tmp_path):
    script = tmp_path / "load_stacks.py"
    script.write_text(LOAD, encoding="utf-8")
    env = dict(os.environ)
    if extra := env.get("NSOLID_TEST_PYTHONPATH"):
        env["PYTHONPATH"] = extra
    out = subprocess.run([PYTHON, str(script)], capture_output=True, text=True, env=env,
                         timeout=60)
    assert out.returncode == 0, out.stderr
    assert out.stdout.split() == ["ok", str(200 * 8)]
