"""No N|Solid counterpart: the stacks the CPU profiler reads, against the
interpreter's own sys._current_frames(). The test holds the GIL across both
reads, so no other thread moves between them."""

import os
import subprocess
import textwrap

from conftest import PYTHON

CHECK = textwrap.dedent("""\
    import sys, threading, time
    import _nsolid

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

    me = threading.get_ident()
    for _ in range(100):
        got, want = _nsolid._sample_stacks(), sys._current_frames()
        ident = {t.native_id: t.ident for t in threading.enumerate()}
        got = {ident[n]: [tuple(f) for f in s] for n, s in got.items()}
        want = {i: frames(f) for i, f in want.items()}
        assert set(got) == set(want), (got, want)
        # The calling thread's own top line moves on: compare its callers' names.
        assert [f[0] for f in got[me]] == [f[0] for f in want[me]]
        for i in got:
            if i != me:
                assert got[i] == want[i], (got[i], want[i])
        time.sleep(0.002)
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
