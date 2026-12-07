"""No N|Solid counterpart: long GIL holds. A thread that keeps the GIL while
another waits for it is reported as a blocked event with reason
BLOCKED_REASON_GIL_HOLD, once it has held it past gilHoldThreshold, and
again when it lets go.

The hog calls libc's usleep through ctypes.PyDLL, whose calls keep the GIL,
as a C extension that never releases it would. A free-threaded build runs
with its GIL on here (PYTHON_GIL=1), as after an extension turns it on: off,
there is nothing to hold."""

import textwrap
import time

import pytest
from conftest import PYTHON

APP = textwrap.dedent("""\
    import ctypes, sys, threading, time

    libc = ctypes.PyDLL(None)  # its calls keep the GIL

    def spin(stop):
        while not stop.is_set():
            sum(range(100))

    def hog(us):
        libc.usleep(us)

    stop = threading.Event()
    if sys.argv[1] == "contended":
        threading.Thread(target=spin, args=(stop,), name="spinner").start()
    print(threading.get_native_id(), flush=True)
    sys.stdin.readline()
    print(time.monotonic(), flush=True)
    hog(int(sys.argv[2]))
    print("done", flush=True)
    stop.set()
    sys.stdin.readline()
""")
HOG_LINE = 10  # hog's call to usleep

REASON_GIL_HOLD = 2


@pytest.fixture
def gil(runtime):
    """The environment that gives the process a GIL."""
    return {"PYTHON_GIL": "1"} if runtime["free_threaded"] else {}


def run(agent, tmp_path, mode, hold_ms, **env):
    """Starts the app; returns it, its path, its main thread's native id, and
    when it started to hog the GIL."""
    app = tmp_path / "gil_app.py"
    app.write_text(APP)
    a = agent(argv=[PYTHON, str(app), mode, str(hold_ms * 1000)], **env)
    a.session()
    holder = int(a.proc.stdout.readline())
    # Past the agent's start-up work, which waits for the GIL too.
    time.sleep(0.5)
    a.proc.stdin.write("\n")
    a.proc.stdin.flush()
    started = float(a.proc.stdout.readline())
    return a, app, holder, started


def test_a_long_hold_is_reported_with_the_holders_stack(console, agent, tmp_path, gil):
    a, app, holder, started = run(agent, tmp_path, "contended", 1500,
                                  NSOLID_GIL_HOLD_THRESHOLD="200", **gil)

    ev = console.wait_event("ExportBlockedLoop", timeout=5)
    arrived = time.monotonic()
    body = ev.message.body
    assert ev.message.common.command == "loop_blocked"
    assert body.reason == REASON_GIL_HOLD
    assert body.gil_holder_thread_id == holder
    # At the threshold, plus at most one tick (50 ms here) after the spinner
    # asked for the GIL, 5 ms into its wait: while the hold goes on, not
    # when it ends.
    assert 200 <= body.blocked_for <= 200 + 50 + 20, body.blocked_for
    assert arrived - started < 1.0, arrived - started
    top = body.stack[0]
    assert (top.function_name, top.script_name, top.line_number) == ("hog", str(app), HOG_LINE)
    assert [f.function_name for f in body.stack] == ["hog", "<module>"]

    assert a.proc.stdout.readline().strip() == "done"
    end = console.wait_event("ExportUnblockedLoop", timeout=5).message
    assert end.common.command == "loop_unblocked"
    assert end.body.reason == REASON_GIL_HOLD
    # From the spinner's request to the first tick after the hold ended.
    assert 1400 <= end.body.blocked_for <= 1500 + 100, end.body.blocked_for
    assert console.count("ExportBlockedLoop") == 1


def test_a_hold_no_thread_waits_for_is_not_reported(console, agent, tmp_path, gil):
    a, _, _, _ = run(agent, tmp_path, "alone", 800, NSOLID_GIL_HOLD_THRESHOLD="100", **gil)
    assert a.proc.stdout.readline().strip() == "done"
    time.sleep(0.3)
    assert console.count("ExportBlockedLoop") == 0
    assert console.count("ExportUnblockedLoop") == 0


def test_a_shorter_hold_than_the_threshold_is_not_reported(console, agent, tmp_path, gil):
    a, _, _, _ = run(agent, tmp_path, "contended", 300, NSOLID_GIL_HOLD_THRESHOLD="1000", **gil)
    assert a.proc.stdout.readline().strip() == "done"
    time.sleep(0.3)
    assert console.count("ExportBlockedLoop") == 0


def test_without_the_gil_nothing_is_held(console, agent, tmp_path, runtime):
    if not runtime["free_threaded"]:
        pytest.skip("this build has a GIL")
    a, _, _, _ = run(agent, tmp_path, "contended", 800, NSOLID_GIL_HOLD_THRESHOLD="100")
    assert a.proc.stdout.readline().strip() == "done"
    time.sleep(0.3)
    assert console.count("ExportBlockedLoop") == 0


def test_the_threshold_is_reconfigured(console, agent):
    a = agent()
    s = a.session()
    body = console.reply(s, "reconfigure", "ExportReconfigure").message.body
    assert body.gilHoldThreshold == 200
    body = console.reply(s, "reconfigure", "ExportReconfigure",
                         reconfigure={"gilHoldThreshold": 50}).message.body
    assert body.gilHoldThreshold == 50
