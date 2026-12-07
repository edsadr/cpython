"""Heap profiles: tracemalloc traces every allocation through the window, and
the ones still live at its end come back as V8's sampling heap profile
(.heapprofile), the call tree N|Solid's heap sampling sends. Mirrors N|Solid's
test-grpc-heap-profile.mjs for what Python's agent does in its place."""

import json
import textwrap

from google.protobuf import struct_pb2

APP = textwrap.dedent("""\
    import json, sys, time, tracemalloc

    def make_leak():
        return [bytearray(1000) for _ in range(2000)]

    class Cache:
        def fill(self):
            self.rows = [str(i) * 50 for i in range(3000)]

    def churn():
        for _ in range(200):
            junk = [bytearray(1000) for _ in range(100)]
        return None

    # The window opens when the agent starts tracing.
    deadline = time.monotonic() + 20
    while not tracemalloc.is_tracing() and time.monotonic() < deadline:
        time.sleep(0.01)
    leak = make_leak()
    cache = Cache()
    cache.fill()
    churn()
    # What tracemalloc itself says those two left live, by their lines.
    snap = tracemalloc.take_snapshot().filter_traces(
        [tracemalloc.Filter(True, __file__)])
    expected = {"make_leak": 0, "fill": 0}
    for stat in snap.statistics("traceback"):
        lines = {f.lineno for f in stat.traceback if f.filename == __file__}
        if 4 in lines:
            expected["make_leak"] += stat.size
        elif 8 in lines:
            expected["fill"] += stat.size
    print(json.dumps(expected), flush=True)
    sys.stdin.readline()
    print(json.dumps(tracemalloc.is_tracing()), flush=True)
    sys.stdin.readline()
""")


def launch(agent, tmp_path, app=APP):
    script = tmp_path / "heap_app.py"
    script.write_text(app)
    a = agent(code=f"import runpy; runpy.run_path({str(script)!r}, run_name='__main__')")
    a.session()
    return a, str(script)


def heap_profile(console, a, timeout=30, **args):
    args.setdefault("thread_id", 0)
    rid = console.command(a.session(), "heap_profile", profile=args)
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


def test_heap_profile_is_what_lives_by_the_stack_that_made_it(console, agent, tmp_path):
    a, script = launch(agent, tmp_path)
    meta = struct_pb2.Struct()
    meta.update({"reason": "conformance"})
    messages = heap_profile(
        console, a, duration=3000, metadata=meta, heap_profile={"track_allocations": True}
    )
    expected = json.loads(a.proc.stdout.readline())
    first, last = messages[0], messages[-1]
    assert not any(m.common.HasField("error") for m in messages)
    assert last.complete
    assert first.format == "v8.heapprofile"
    assert first.common.command == "heap_profile"
    assert first.thread_id == 0
    assert dict(first.metadata) == {"reason": "conformance"}
    assert 2500 <= last.end_ts - last.start_ts <= 10000
    assert last.duration == int(last.end_ts - last.start_ts)
    doc = json.loads(b"".join(m.data for m in messages))
    assert set(doc) == {"head", "samples"}
    head = doc["head"]
    assert head["callFrame"]["functionName"] == "(root)"

    found = {}
    ids = set()
    scripts = {}
    for node, path in nodes(head):
        frame = node["callFrame"]
        assert node["id"] not in ids
        ids.add(node["id"])
        assert frame["columnNumber"] == -1
        # One scriptId per file.
        if frame["url"]:
            assert scripts.setdefault(frame["url"], frame["scriptId"]) == frame["scriptId"]
        if frame["url"] == script:
            # The script's own code runs in <module>, its def and class lines too.
            assert path[5] == "<module>", path
            if path[-2:] in (
                ("<module>", "make_leak"),
                ("<module>", "Cache.fill"),
                ("<module>", "churn"),
            ):
                found[path[-1]] = (node, path)

    # Named as CPU profiles name them: qualified name, first line 0-based.
    leak, path = found["make_leak"]
    assert leak["callFrame"]["lineNumber"] == 2
    fill, _ = found["Cache.fill"]
    assert fill["callFrame"]["lineNumber"] == 6
    # Within 10% of what tracemalloc says the two left live.
    assert expected["make_leak"] > 2_000_000
    assert abs(total(leak) - expected["make_leak"]) <= expected["make_leak"] / 10
    assert abs(total(fill) - expected["fill"]) <= expected["fill"] / 10
    # What churn() made it freed: little or nothing of it is left.
    if "churn" in found:
        assert total(found["churn"][0]) < 64 * 1024
    # The agent's own work is not in it.
    for node, _ in nodes(head):
        url = node["callFrame"]["url"]
        assert "/nsolid/_heap.py" not in url and "/nsolid/_provider.py" not in url
    # And tracing stopped with the window.
    a.proc.stdin.write("\n")
    a.proc.stdin.flush()
    assert json.loads(a.proc.stdout.readline()) is False
    a.proc.stdin.write("\n")
    a.proc.stdin.flush()


NAMES = textwrap.dedent("""\
    import json, tracemalloc
    from nsolid import _heap

    tracemalloc.start(30)

    def deco(f):
        return f

    @deco
    def decorated():
        return [object() for _ in range(100)]

    class Outer:
        rows = [str(i) * 20 for i in range(100)]

        class Inner:
            def method(self):
                def nested():
                    return [str(i) * 30 for i in range(100)]
                return nested()

    def mapper(xs):
        return list(map(lambda x: str(x) * 40, xs))

    def gen(xs):
        return list(
            str(x) * 50
            for x in xs
        )

    def callback():
        return lambda: [str(i) * 60 for i in range(100)]

    def recurse(n):
        return [str(n) * 70] + recurse(n - 1) if n else []

    keep = [decorated(), Outer.Inner().method(), mapper(range(100)), gen(range(100)),
            callback()(), recurse(5)]
    profile = _heap.sampling_profile(_heap.live_traces())
    print(json.dumps(profile), flush=True)
""")


def test_heap_profile_names_frames_as_cpu_profiles_do(agent, tmp_path):
    script = tmp_path / "names_app.py"
    script.write_text(NAMES)
    a = agent(script=str(script))
    doc = json.loads(a.proc.stdout.readline())
    a.kill()
    paths = {}
    for node, path in nodes(doc["head"]):
        if node["callFrame"]["url"] == str(script) and node["selfSize"] > 0:
            paths[path[1:]] = node["callFrame"]["lineNumber"]
    # The decorator line runs in <module>; the function from its decorator line.
    assert paths[("<module>", "decorated")] == 8
    # A class body is named for its class, and a class in a class with a dot.
    assert ("<module>", "Outer") in paths
    assert paths[("<module>", "Outer.Inner.method", "Outer.Inner.method.<locals>.nested")] == 17
    # A lambda or a generator expression called from its own statement.
    assert ("<module>", "mapper", "mapper.<locals>.<lambda>") in paths
    assert ("<module>", "gen", "gen.<locals>.<genexpr>") in paths
    # A lambda called from elsewhere: named for the function around it.
    assert ("<module>", "callback") in paths
    # Recursion nests, as in a CPU profile.
    assert ("<module>",) + ("recurse",) * 5 in paths
    # Nothing is named for a function it is not in.
    names = {n for p in paths for n in p}
    assert names <= {
        "<module>",
        "decorated",
        "Outer",
        "Outer.Inner",
        "Outer.Inner.method",
        "Outer.Inner.method.<locals>.nested",
        "mapper",
        "mapper.<locals>.<lambda>",
        "gen",
        "gen.<locals>.<genexpr>",
        "callback",
        "recurse",
    }, names


def test_heap_profile_is_for_thread_0(console, agent):
    a = agent()
    messages = heap_profile(console, a, thread_id=1, duration=100)
    assert len(messages) == 1
    assert messages[0].common.error.code == 400
    assert messages[0].complete


def test_one_heap_profile_at_a_time(console, agent):
    a = agent()
    rid = console.command(a.session(), "heap_profile", profile={"thread_id": 0, "duration": 3000})
    second = heap_profile(console, a, duration=100)
    assert second[0].common.error.code == 409
    assert second[0].common.error.message == "a heap profile is running"
    ev = console.wait_event("ExportAsset", lambda e: e.message[0].common.requestId == rid, 30)
    assert ev.message[0].format == "v8.heapprofile"
    # Once it is sent, another can start.
    third = heap_profile(console, a, duration=100)
    assert not third[0].common.HasField("error")


def test_heap_profile_leaves_the_applications_tracemalloc_alone(console, agent):
    a = agent(
        code="""
        import sys, tracemalloc
        tracemalloc.start(5)
        print("tracing", flush=True)
        sys.stdin.readline()
        print(tracemalloc.is_tracing(), tracemalloc.get_traceback_limit(), flush=True)
        sys.stdin.readline()
    """
    )
    assert a.proc.stdout.readline().strip() == "tracing"
    messages = heap_profile(console, a, duration=100)
    assert len(messages) == 1
    assert messages[0].common.error.code == 409
    assert "tracemalloc" in messages[0].common.error.message
    a.proc.stdin.write("\n")
    a.proc.stdin.flush()
    assert a.proc.stdout.readline().split() == ["True", "5"]


def test_heap_profile_stopped_by_the_application_fails(console, agent):
    a = agent(
        code="""
        import sys, time, tracemalloc
        while not tracemalloc.is_tracing():
            time.sleep(0.01)
        tracemalloc.stop()
        sys.stdin.readline()
    """
    )
    messages = heap_profile(console, a, duration=1000)
    assert len(messages) == 1
    assert messages[0].common.error.code == 500
    assert "stopped tracemalloc" in messages[0].common.error.message


def test_stopping_the_agent_stops_its_tracing(console, agent):
    a = agent(
        code="""
        import sys, time, tracemalloc, nsolid
        while not tracemalloc.is_tracing():
            time.sleep(0.01)
        nsolid.stop()
        print(tracemalloc.is_tracing(), flush=True)
        sys.stdin.readline()
    """
    )
    console.command(a.session(), "heap_profile", profile={"thread_id": 0, "duration": 60000})
    assert a.proc.stdout.readline().strip() == "False"


def test_forking_stops_its_tracing(console, agent):
    a = agent(
        code="""
        import os, sys, time, tracemalloc
        while not tracemalloc.is_tracing():
            time.sleep(0.01)
        pid = os.fork()
        if pid == 0:
            print("child", tracemalloc.is_tracing(), flush=True)
            os._exit(0)
        os.waitpid(pid, 0)
        print("parent", tracemalloc.is_tracing(), flush=True)
        sys.stdin.readline()
    """
    )
    console.command(a.session(), "heap_profile", profile={"thread_id": 0, "duration": 60000})
    lines = sorted(a.proc.stdout.readline().split() for _ in range(2))
    assert lines == [["child", "False"], ["parent", "False"]]
