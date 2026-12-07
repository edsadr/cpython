"""Mirrors N|Solid's blocked loop events and loop metrics, for asyncio. A
callback that runs past blockedLoopThreshold is reported as loop_blocked,
with the loop thread's stack, while it runs, and as loop_unblocked when it
ends; the main thread's loop is thread 0, as N|Solid's main thread is."""

import textwrap
import time

from conftest import PYTHON

APP = textwrap.dedent("""\
    import asyncio, sys, threading, time

    def block(seconds):
        time.sleep(seconds)

    async def step(seconds):
        time.sleep(seconds)

    def interrupt():
        raise KeyboardInterrupt

    async def busy(seconds):
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            time.sleep(0.005)
            await asyncio.sleep(0)

    async def main(mode, seconds):
        loop = asyncio.get_running_loop()
        print(threading.get_native_id(), flush=True)
        await loop.run_in_executor(None, sys.stdin.readline)
        print(time.monotonic(), flush=True)
        if mode == "callback":
            loop.call_soon(block, seconds)
            await asyncio.sleep(0.05)
        elif mode == "task":
            await asyncio.create_task(step(seconds))
        elif mode == "idle":
            await asyncio.sleep(seconds)
        elif mode == "busy":
            await busy(seconds)
        elif mode == "raise":
            loop.call_soon(interrupt)
            await asyncio.sleep(1)
        print("done", flush=True)
        await loop.run_in_executor(None, sys.stdin.readline)

    mode, seconds = sys.argv[1], float(sys.argv[2])
    if mode == "raise":  # out of the loop and its callback, then idle in another
        try:
            asyncio.run(main(mode, seconds))
        except KeyboardInterrupt:
            asyncio.run(main("idle", seconds))
    elif len(sys.argv) > 3:  # the loop on a thread of its own
        t = threading.Thread(target=asyncio.run, args=(main(mode, seconds),), name="looper")
        t.start()
        t.join()
    else:
        asyncio.run(main(mode, seconds))
""")
BLOCK_LINE = 4  # block's time.sleep
STEP_LINE = 7  # step's time.sleep

REASON_EVENT_LOOP = 1


def run(agent, tmp_path, mode, seconds, *extra, **env):
    """Starts the app; returns it, its path, its loop thread's native id and
    when the loop started the work."""
    app = tmp_path / "loop_app.py"
    app.write_text(APP)
    env.setdefault("NSOLID_BLOCKED_LOOP_THRESHOLD", "200")
    a = agent(argv=[PYTHON, str(app), mode, str(seconds), *extra], **env)
    a.session()
    loop_thread = int(a.proc.stdout.readline())
    a.proc.stdin.write("\n")
    a.proc.stdin.flush()
    started = float(a.proc.stdout.readline())
    return a, app, loop_thread, started


def blocked_and_unblocked(console, started):
    ev = console.wait_event("ExportBlockedLoop", timeout=5)
    arrived = time.monotonic()
    end = console.wait_event("ExportUnblockedLoop", timeout=5)
    return ev.message, arrived - started, end.message


def frames(body):
    return [(f.function_name, f.line_number) for f in body.stack]


def test_a_blocking_callback_is_reported_with_its_stack(console, agent, tmp_path):
    a, app, _, started = run(agent, tmp_path, "callback", 1)
    ev, after, end = blocked_and_unblocked(console, started)
    assert ev.common.command == "loop_blocked"
    body = ev.body
    assert body.reason == REASON_EVENT_LOOP
    assert body.thread_id == 0
    # At the threshold, plus at most one tick (50 ms here): while it runs.
    assert 200 <= body.blocked_for <= 200 + 50 + 20, body.blocked_for
    assert after < 0.9, after
    assert body.callback_cntr > 0
    top = body.stack[0]
    assert (top.function_name, top.script_name, top.line_number) == ("block", str(app), BLOCK_LINE)
    names = [f.function_name for f in body.stack]
    assert names[1] == "Handle._run", names
    assert names[-1] == "<module>"

    assert a.proc.stdout.readline().strip() == "done"
    assert end.common.command == "loop_unblocked"
    assert end.body.reason == REASON_EVENT_LOOP
    assert end.body.thread_id == 0
    assert end.body.loop_id == body.loop_id
    assert end.body.callback_cntr == body.callback_cntr
    assert 1000 <= end.body.blocked_for <= 1100, end.body.blocked_for
    time.sleep(0.2)
    assert console.count("ExportBlockedLoop") == 1


def test_a_blocking_task_step_is_reported_with_its_coroutine(console, agent, tmp_path):
    a, app, _, started = run(agent, tmp_path, "task", 0.6)
    ev, _, end = blocked_and_unblocked(console, started)
    top = ev.body.stack[0]
    assert (top.function_name, top.line_number) == ("step", STEP_LINE)
    assert ev.body.stack[1].function_name == "Handle._run"
    assert 600 <= end.body.blocked_for <= 700, end.body.blocked_for


def test_a_loop_on_another_thread_goes_by_its_native_id(console, agent, tmp_path):
    a, _, loop_thread, started = run(agent, tmp_path, "callback", 0.5, "thread")
    ev, _, end = blocked_and_unblocked(console, started)
    assert ev.body.thread_id == loop_thread
    assert end.body.thread_id == loop_thread
    assert ev.body.stack[0].function_name == "block"
    assert ev.body.stack[-1].function_name == "Thread._bootstrap"


def test_a_callback_an_exception_ends_is_not_left_running(console, agent, tmp_path):
    """KeyboardInterrupt leaves Handle._run by unwinding, not returning."""
    a, _, _, _ = run(agent, tmp_path, "raise", 0.8)
    # The second loop's own handshake, after the first ended by the exception.
    a.proc.stdout.readline()
    a.proc.stdin.write("\n")
    a.proc.stdin.flush()
    a.proc.stdout.readline()
    assert a.proc.stdout.readline().strip() == "done"
    time.sleep(0.3)
    assert console.count("ExportBlockedLoop") == 0


def test_a_callback_shorter_than_the_threshold_is_not_reported(console, agent, tmp_path):
    a, _, _, _ = run(agent, tmp_path, "callback", 0.3, NSOLID_BLOCKED_LOOP_THRESHOLD="1000")
    assert a.proc.stdout.readline().strip() == "done"
    time.sleep(0.3)
    assert console.count("ExportBlockedLoop") == 0


def test_asyncio_tracking_off_reports_nothing(console, agent, tmp_path):
    a, _, _, _ = run(agent, tmp_path, "callback", 0.5, NSOLID_ASYNCIO_TRACKING="0")
    assert a.proc.stdout.readline().strip() == "done"
    time.sleep(0.5)
    assert console.count("ExportBlockedLoop") == 0
    assert not any("loopUtilization" in loop_metrics(e) for e in metrics_events(console))


def test_asyncio_tracking_is_reconfigured(console, agent, tmp_path):
    app = tmp_path / "loop_app.py"
    app.write_text(APP)
    a = agent(argv=[PYTHON, str(app), "callback", "0.5"], NSOLID_ASYNCIO_TRACKING="0",
              NSOLID_BLOCKED_LOOP_THRESHOLD="200")
    s = a.session()
    a.proc.stdout.readline()
    body = console.reply(s, "reconfigure", "ExportReconfigure").message.body
    assert body.asyncioTracking is False
    body = console.reply(s, "reconfigure", "ExportReconfigure",
                         reconfigure={"asyncioTracking": True}).message.body
    assert body.asyncioTracking is True
    time.sleep(0.3)  # the agent's thread passes it on at its next tick
    a.proc.stdin.write("\n")
    a.proc.stdin.flush()
    ev = console.wait_event("ExportBlockedLoop", timeout=5)
    assert ev.message.body.stack[0].function_name == "block"


def metrics_events(console):
    return [e for e in list(console.events) if e.method == "OtlpMetrics"]


def loop_metrics(event):
    rm = event.message.resource_metrics[0]
    return {m.name: m for sm in rm.scope_metrics for m in sm.metrics if m.name.startswith("loop")}


def point_of(metric):
    p = (metric.gauge if metric.HasField("gauge") else metric.sum).data_points[0]
    attrs = {kv.key: kv.value for kv in p.attributes}
    assert attrs["thread.id"].int_value == 0
    return p


def test_an_idle_loop_is_idle(console, agent, tmp_path):
    a, _, _, _ = run(agent, tmp_path, "idle", 1.5)
    ev = console.wait_event(
        "OtlpMetrics", lambda e: "loopUtilization" in loop_metrics(e)
        and point_of(loop_metrics(e)["loopIdlePercent"]).as_double > 90, timeout=5)
    m = loop_metrics(ev)
    assert point_of(m["loopUtilization"]).as_double < 0.1
    assert point_of(m["loopIdleTime"]).as_int > 100_000_000
    assert point_of(m["loopIterations"]).as_int >= 2
    assert m["loopIterations"].sum.is_monotonic


def test_a_busy_loop_is_busy(console, agent, tmp_path):
    a, _, _, _ = run(agent, tmp_path, "busy", 1.5)
    ev = console.wait_event(
        "OtlpMetrics", lambda e: "loopUtilization" in loop_metrics(e)
        and point_of(loop_metrics(e)["loopUtilization"]).as_double > 0.8, timeout=5)
    m = loop_metrics(ev)
    assert point_of(m["loopIdlePercent"]).as_double < 20
    # One iteration per await of asyncio.sleep(0), each ~5 ms of work.
    assert point_of(m["loopIterations"]).as_int > 20


def test_without_asyncio_there_are_no_loop_metrics(console, agent):
    a = agent()
    s = a.session()
    console.wait_event("OtlpMetrics", lambda e: e.agent_id == s.agent_id)
    time.sleep(0.5)
    assert not any(loop_metrics(e) for e in metrics_events(console))


def test_another_tool_keeps_its_events(console, agent, tmp_path):
    """The agent takes a free tool id and leaves the others' alone."""
    code = textwrap.dedent("""\
        import sys
        m = sys.monitoring
        m.use_tool_id(3, "other")
        seen = []
        m.register_callback(3, m.events.PY_START, lambda code, off: seen.append(code.co_name))
        import asyncio
        def mine(): pass
        m.set_local_events(3, mine.__code__, m.events.PY_START)
        mine()
        print(m.get_tool(3), m.get_tool(4), seen, flush=True)
        sys.stdin.readline()
    """)
    a = agent(code=code)
    a.session()
    assert a.proc.stdout.readline().split() == ["other", "N|Solid", "['mine']"]
