"""Heap sampling: an allocator hook samples allocations as Python makes them,
about one every sample_interval bytes, and the samples still live at the end
of the window come back as V8's sampling heap profile (.heapprofile), each
standing for the bytes its sampling missed. Mirrors N|Solid's
test-grpc-heap-sampling.mjs."""

import json
import os
import subprocess
import textwrap

from conftest import PYTHON, SLOW
from google.protobuf import struct_pb2

# The app tells when the window opens by the object allocator changing. It
# says "ready" once it has read the allocator it started with: the command
# must come after, or the hook would be what it started with.
PROBE = textwrap.dedent("""\
    import ctypes, time

    class _Allocator(ctypes.Structure):
        _fields_ = [(n, ctypes.c_void_p) for n in ("ctx", "malloc", "calloc", "realloc", "free")]

    _get = ctypes.pythonapi.PyMem_GetAllocator
    _get.argtypes = [ctypes.c_int, ctypes.POINTER(_Allocator)]

    def obj_malloc():
        a = _Allocator()
        _get(2, ctypes.byref(a))  # PYMEM_DOMAIN_OBJ
        return a.malloc

    ORIGINAL = obj_malloc()

    def wait_hooked():
        deadline = time.monotonic() + 20
        while obj_malloc() == ORIGINAL and time.monotonic() < deadline:
            time.sleep(0.01)
        return obj_malloc() != ORIGINAL

    def hooked():
        return obj_malloc() != ORIGINAL

    print("ready", flush=True)
""")

APP = PROBE + textwrap.dedent("""\
    import json, sys, tracemalloc

    def make_leak():
        return [bytearray(1000) for _ in range(20000)]

    def make_leak_untraced():
        return [bytearray(1000) for _ in range(20000)]

    def churn():
        for _ in range(200):
            junk = [bytearray(1000) for _ in range(100)]
        return None

    assert wait_hooked()
    # The app traces with tracemalloc in the middle of the window: what it
    # says make_leak left live is what the samples must come to.
    tracemalloc.start()
    leak = make_leak()
    snap = tracemalloc.take_snapshot().filter_traces([tracemalloc.Filter(True, __file__)])
    tracemalloc.stop()
    expected = sum(
        stat.size for stat in snap.statistics("traceback")
        if any(f.lineno == LEAK_LINE for f in stat.traceback if f.filename == __file__)
    )
    # Sampling goes on once tracemalloc gives the allocator back.
    churn()
    untraced = make_leak_untraced()
    print(json.dumps({"make_leak": expected}), flush=True)
    sys.stdin.readline()
    print(json.dumps(hooked()), flush=True)
    sys.stdin.readline()
""")


def leak_line(app: str) -> int:
    """make_leak's list comprehension, 1-based."""
    lines = app.splitlines()
    i = lines.index("def make_leak():")
    return i + 2


def launch(agent, tmp_path, app=APP):
    script = tmp_path / "sampling_app.py"
    script.write_text(app.replace("LEAK_LINE", str(leak_line(app))) if "LEAK_LINE" in app else app)
    a = agent(code=f"import runpy; runpy.run_path({str(script)!r}, run_name='__main__')")
    a.session()
    assert a.proc.stdout.readline().strip() == "ready"
    return a, str(script)


def heap_sampling(console, a, timeout=30, **args):
    args.setdefault("thread_id", 0)
    rid = console.command(a.session(), "heap_sampling", profile=args)
    ev = console.wait_event("ExportAsset", lambda e: e.message[0].common.requestId == rid, timeout)
    return ev.message


def nodes(head):
    """Every node with its path of function names from the root."""
    stack = [(head, ())]
    while stack:
        node, path = stack.pop()
        path = path + (node["callFrame"]["functionName"],)
        yield node, path
        stack.extend((c, path) for c in node["children"])


def total(node) -> int:
    return node["selfSize"] + sum(total(c) for c in node["children"])


def test_heap_sampling_estimates_what_lives_by_the_stack_that_made_it(console, agent, tmp_path):
    a, script = launch(agent, tmp_path)
    meta = struct_pb2.Struct()
    meta.update({"reason": "conformance"})
    messages = heap_sampling(
        console,
        a,
        duration=4000 * SLOW,
        metadata=meta,
        heap_sampling={"sample_interval": 8192, "stack_depth": 32},
    )
    expected = json.loads(a.proc.stdout.readline())["make_leak"]
    first, last = messages[0], messages[-1]
    assert not any(m.common.HasField("error") for m in messages)
    assert last.complete
    assert first.format == "v8.heapprofile"
    assert first.common.command == "heap_sampling"
    assert first.thread_id == 0
    assert dict(first.metadata) == {"reason": "conformance"}
    assert 3500 * SLOW <= last.end_ts - last.start_ts <= 15000 * SLOW
    assert last.duration == int(last.end_ts - last.start_ts)
    doc = json.loads(b"".join(m.data for m in messages))
    assert set(doc) == {"head", "samples"}
    head = doc["head"]
    assert head["callFrame"]["functionName"] == "(root)"

    by_id = {}
    scripts = {}
    leaks = {"make_leak": 0, "make_leak_untraced": 0}
    for node, path in nodes(head):
        frame = node["callFrame"]
        assert node["id"] not in by_id
        by_id[node["id"]] = node
        assert frame["columnNumber"] == -1
        if frame["url"]:
            assert scripts.setdefault(frame["url"], frame["scriptId"]) == frame["scriptId"]
        if frame["url"] == script and path[-1] in leaks and path[-2] == "<module>":
            if path[-1] == "make_leak":
                # Named as CPU profiles name them: its def line, 0-based.
                assert frame["lineNumber"] == leak_line(APP) - 2
            leaks[path[-1]] += total(node)
        # Nothing of the agent's own.
        assert "/nsolid/_heap.py" not in frame["url"]
        assert "/nsolid/_provider.py" not in frame["url"]
        # Only live samples: a subtree with nothing live is left out.
        assert total(node) > 0 or node is head

    # Within 10% of what tracemalloc says make_leak left live, whether or not
    # tracemalloc traced at the time.
    assert expected > 20_000_000
    assert abs(leaks["make_leak"] - expected) <= expected / 10, (leaks, expected)
    assert abs(leaks["make_leak_untraced"] - expected) <= expected / 10, (leaks, expected)

    # Each sample is a node's, and the samples of a node make its selfSize.
    selves = {}
    ordinals = []
    for s in doc["samples"]:
        assert s["nodeId"] in by_id
        assert s["size"] > 0
        selves[s["nodeId"]] = selves.get(s["nodeId"], 0) + s["size"]
        ordinals.append(s["ordinal"])
    assert ordinals == sorted(set(ordinals))
    for node_id, node in by_id.items():
        assert abs(node["selfSize"] - selves.get(node_id, 0)) <= 1 + len(doc["samples"]) / 2

    # And the hook was taken out with the window.
    a.proc.stdin.write("\n")
    a.proc.stdin.flush()
    assert json.loads(a.proc.stdout.readline()) is False
    a.proc.stdin.write("\n")
    a.proc.stdin.flush()


def test_heap_sampling_is_for_thread_0(console, agent):
    a = agent()
    messages = heap_sampling(console, a, thread_id=1, duration=100)
    assert len(messages) == 1
    assert messages[0].common.error.code == 400
    assert messages[0].common.error.message == (
        "heap sampling covers the whole process: ask for thread 0"
    )
    assert messages[0].complete


def test_one_heap_sampling_at_a_time(console, agent):
    a = agent()
    rid = console.command(a.session(), "heap_sampling", profile={"thread_id": 0, "duration": 3000})
    second = heap_sampling(console, a, duration=100)
    assert second[0].common.error.code == 409
    assert second[0].common.error.message == "heap sampling is running"
    ev = console.wait_event("ExportAsset", lambda e: e.message[0].common.requestId == rid, 30)
    assert ev.message[0].format == "v8.heapprofile"
    third = heap_sampling(console, a, duration=100)
    assert not third[0].common.HasField("error")


def test_heap_sampling_waits_for_the_applications_tracemalloc(console, agent):
    # tracemalloc started first would take the hook out when it stops.
    a = agent(
        code="""
        import sys, tracemalloc
        tracemalloc.start()
        print("tracing", flush=True)
        sys.stdin.readline()
    """
    )
    assert a.proc.stdout.readline().strip() == "tracing"
    messages = heap_sampling(console, a, duration=100)
    assert len(messages) == 1
    assert messages[0].common.error.code == 409
    assert "tracemalloc" in messages[0].common.error.message


def test_a_heap_profile_during_heap_sampling(console, agent):
    # The heap profile's tracemalloc wraps the hook, and gives it back.
    a = agent()
    rid = console.command(a.session(), "heap_sampling", profile={"thread_id": 0, "duration": 3000})
    profile = console.command(
        a.session(), "heap_profile", profile={"thread_id": 0, "duration": 500}
    )
    ev = console.wait_event("ExportAsset", lambda e: e.message[0].common.requestId == profile, 30)
    assert not ev.message[0].common.HasField("error")
    ev = console.wait_event("ExportAsset", lambda e: e.message[0].common.requestId == rid, 30)
    assert not ev.message[0].common.HasField("error")
    assert ev.message[0].format == "v8.heapprofile"


def test_stopping_the_agent_takes_the_hook_out(console, agent):
    a = agent(
        code=PROBE
        + textwrap.dedent("""
        import sys, nsolid
        assert wait_hooked()
        nsolid.stop()
        print(hooked(), flush=True)
        sys.stdin.readline()
    """)
    )
    assert a.proc.stdout.readline().strip() == "ready"
    console.command(a.session(), "heap_sampling", profile={"thread_id": 0, "duration": 60000})
    assert a.proc.stdout.readline().strip() == "False"


def test_forking_takes_the_hook_out(console, agent):
    a = agent(
        code=PROBE
        + textwrap.dedent("""
        import os, sys
        assert wait_hooked()
        pid = os.fork()
        if pid == 0:
            print("child", hooked(), flush=True)
            os._exit(0)
        os.waitpid(pid, 0)
        print("parent", hooked(), flush=True)
        sys.stdin.readline()
    """)
    )
    assert a.proc.stdout.readline().strip() == "ready"
    console.command(a.session(), "heap_sampling", profile={"thread_id": 0, "duration": 60000})
    lines = sorted(a.proc.stdout.readline().split() for _ in range(2))
    assert lines == [["child", "False"], ["parent", "False"]]


SUB = """
import time
ns = {}
leak = "keep = [bytearray(1000) for _ in range(10000)]"
exec(compile(leak, "subinterpreter_leak.py", "exec"), ns)
time.sleep(6)
"""

SUBAPP = PROBE + textwrap.dedent("""\
    import sys, threading

    def run(code):
        try:
            from concurrent import interpreters  # 3.14 and later
            interp = interpreters.create()
            try:
                interp.exec(code)
            finally:
                interp.close()
            return
        except ImportError:
            pass
        try:
            import _interpreters as low  # 3.13
        except ImportError:
            import _xxsubinterpreters as low  # 3.12
        interp = low.create()
        try:
            run = low.exec if hasattr(low, "exec") else low.run_string
            failed = run(interp, code)
            if failed:
                raise RuntimeError(failed)
        finally:
            low.destroy(interp)

    def main_leak():
        return [bytearray(1000) for _ in range(10000)]

    assert wait_hooked()
    t = threading.Thread(target=run, args=(SUB,), name="sub")
    t.start()
    leak = main_leak()
    t.join()
    print("done", flush=True)
    sys.stdin.readline()
""")


def test_a_subinterpreters_allocations_are_program(console, agent, tmp_path):
    # The agent keeps no code object of another interpreter's: what a
    # subinterpreter allocates is sampled, under (program).
    a, script = launch(agent, tmp_path, app=f"SUB = {SUB!r}\n" + SUBAPP)
    messages = heap_sampling(
        console, a, duration=3000, heap_sampling={"sample_interval": 8192, "stack_depth": 32}
    )
    assert not any(m.common.HasField("error") for m in messages)
    doc = json.loads(b"".join(m.data for m in messages))
    program = 0
    main_leak = 0
    for node, path in nodes(doc["head"]):
        url = node["callFrame"]["url"]
        assert url != "subinterpreter_leak.py", path
        if path[1:] == ("(program)",):
            program += total(node)
        if path[-1] == "main_leak" and url == script:
            main_leak += total(node)
    # Each leak is about 10.6 MB.
    assert program > 8_000_000
    assert main_leak > 8_000_000
    assert a.proc.stdout.readline().strip() == "done"
    a.proc.stdin.write("\n")
    a.proc.stdin.flush()


# Hooks going in and out while eight threads allocate, as on a free-threaded
# build: no thread may pair one allocator's function with another's context.
CHURN = textwrap.dedent("""\
    import threading, time
    import _nsolid

    stop = threading.Event()

    def churn():
        keep = []
        while not stop.is_set():
            keep.append([bytearray(64 * (i % 50 + 1)) for i in range(200)])
            keep.append({i: str(i) * 3 for i in range(100)})
            if len(keep) > 50:
                del keep[:25]

    threads = [threading.Thread(target=churn) for _ in range(8)]
    for t in threads:
        t.start()
    try:
        for r in range(200):
            assert _nsolid._heap_sampling_start(4096 if r % 2 else 65536, 32) is None
            time.sleep(0.002)
            nodes, samples, replaced = _nsolid._heap_sampling_stop()
            assert not replaced and nodes
    finally:
        stop.set()
        for t in threads:
            t.join()
    print("ok")
""")


def test_hooks_go_in_and_out_while_threads_allocate(tmp_path):
    script = tmp_path / "churn.py"
    script.write_text(CHURN)
    env = dict(os.environ)
    if extra := env.get("NSOLID_TEST_PYTHONPATH"):
        env["PYTHONPATH"] = extra
    out = subprocess.run([PYTHON, str(script)], capture_output=True, text=True, env=env,
                         timeout=120)
    assert out.returncode == 0, out.stderr[-2000:]
    assert out.stdout.strip() == "ok"
