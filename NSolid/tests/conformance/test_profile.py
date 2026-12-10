"""Mirrors N|Solid's test/agents/test-grpc-profile.mjs: a CPU profile streams
as Assets that make up one V8 .cpuprofile, with the command's metadata on
the first and the timing on the last."""

import json
import textwrap
import time

from google.protobuf import struct_pb2

APP = textwrap.dedent("""\
    import gc, sys, threading, time

    def busy_main(until):
        x = 0
        while time.monotonic() < until:
            x += 1
        return x

    def spin(stop):
        n = 0
        while not stop.is_set():
            n += 1

    def idle_wait(ev):
        ev.wait()

    class Cycle:
        def __init__(self):
            self.me = self

    def collect(until):
        while time.monotonic() < until:
            for _ in range(20000):
                Cycle()
            gc.collect()

    stop = threading.Event()
    spinner = threading.Thread(target=spin, args=(stop,), name="spinner")
    waiter = threading.Thread(target=idle_wait, args=(stop,), name="waiter")
    if "threads" in sys.argv:
        spinner.start()
        waiter.start()
    print(spinner.native_id, waiter.native_id, flush=True)
    work, seconds = sys.stdin.readline().split()
    if work == "busy":
        busy_main(time.monotonic() + float(seconds))
    elif work == "gc":
        collect(time.monotonic() + float(seconds))
    else:
        time.sleep(float(seconds))
    stop.set()
    print("done", flush=True)
    sys.stdin.readline()
""")


def line_of(text: str) -> int:
    return APP.splitlines().index(text) + 1


def launch(agent, tmp_path, *words):
    script = tmp_path / "profiled_app.py"
    script.write_text(APP)
    a = agent(code=f"import sys, runpy; sys.argv = [{str(script)!r}, *{list(words)!r}]; "
              f"runpy.run_path({str(script)!r}, run_name='__main__')")
    spinner, waiter = (int(x) if x != "None" else 0 for x in a.proc.stdout.readline().split())
    return a, script, spinner, waiter


def profile(console, a, timeout=15, **args):
    rid = console.command(a.session(), "profile", profile=args)
    ev = console.wait_event("ExportAsset", lambda e: e.message[0].common.requestId == rid,
                            timeout)
    return ev.message


def parse(messages) -> dict:
    assert messages[-1].complete
    assert not any(m.common.HasField("error") for m in messages)
    return json.loads(b"".join(m.data for m in messages))


def check_shape(p: dict) -> dict[int, dict]:
    nodes = {n["id"]: n for n in p["nodes"]}
    assert p["nodes"][0]["id"] == 1
    assert p["nodes"][0]["callFrame"]["functionName"] == "(root)"
    for n in p["nodes"]:
        for c in n.get("children", []):
            assert c in nodes
        assert n["hitCount"] >= 0
    assert len(p["samples"]) == len(p["timeDeltas"])
    assert all(s in nodes for s in p["samples"])
    assert all(d >= 0 for d in p["timeDeltas"])
    assert sum(p["timeDeltas"]) <= p["endTime"] - p["startTime"]
    hits = {}
    for s in p["samples"]:
        hits[s] = hits.get(s, 0) + 1
    for n in p["nodes"]:
        assert n["hitCount"] == hits.get(n["id"], 0)
    return nodes


def paths(p: dict) -> dict[int, list[str]]:
    """Each node's path of function names from the root."""
    parent = {c: n["id"] for n in p["nodes"] for c in n.get("children", [])}
    names = {n["id"]: n["callFrame"]["functionName"] for n in p["nodes"]}
    out = {}
    for nid in names:
        path, at = [], nid
        while at in names:
            path.append(names[at])
            at = parent.get(at)
        out[nid] = path[::-1]
    return out


def by_name(p: dict, name: str) -> list[dict]:
    return [n for n in p["nodes"] if n["callFrame"]["functionName"] == name]


def test_every_thread(console, agent, tmp_path):
    a, script, spinner, waiter = launch(agent, tmp_path, "threads")
    meta = struct_pb2.Struct()
    meta.update({"reason": "conformance"})
    before = time.time() * 1000
    a.proc.stdin.write("busy 3\n")
    a.proc.stdin.flush()
    messages = profile(console, a, thread_id=0, duration=1000, metadata=meta)
    after = time.time() * 1000

    first, last = messages[0], messages[-1]
    assert first.thread_id == 0
    assert dict(first.metadata) == {"reason": "conformance"}
    assert 900 <= last.duration <= 2000
    assert before - 1000 <= last.start_ts < last.end_ts <= after + 1000

    p = parse(messages)
    nodes = check_shape(p)
    assert len(p["samples"]) >= 50
    tree = paths(p)

    busy = by_name(p, "busy_main")
    assert busy, "the main thread's function is in the profile"
    for n in busy:
        assert n["callFrame"]["url"] == str(script)
        assert n["callFrame"]["lineNumber"] == line_of("def busy_main(until):") - 1
        assert n["callFrame"]["columnNumber"] == -1
        assert tree[n["id"]][0] == "(root)" and "(thread: spinner)" not in tree[n["id"]]
        for t in n.get("positionTicks", []):
            assert line_of("def busy_main(until):") < t["line"] <= line_of("    return x")

    spins = by_name(p, "spin")
    assert spins, "another thread's function is in the profile"
    for n in spins:
        assert tree[n["id"]][:2] == ["(root)", "(thread: spinner)"]
    # A thread that waits is never on a CPU.
    assert not by_name(p, "idle_wait")
    assert sum(nodes[s]["callFrame"]["functionName"] in ("busy_main", "spin")
               for s in p["samples"]) >= len(p["samples"]) * 0.8
    a.proc.stdin.write("\n")


def test_a_thread_that_ends_during_the_profile_keeps_its_name(console, agent, tmp_path):
    a, _, _, _ = launch(agent, tmp_path, "threads")
    a.proc.stdin.write("sleep 0.6\n")  # then the spinner stops, long before the profile
    a.proc.stdin.flush()
    p = parse(profile(console, a, thread_id=0, duration=1500))
    assert a.proc.stdout.readline().strip() == "done"
    tree = paths(p)
    spins = by_name(p, "spin")
    assert spins
    for n in spins:
        assert tree[n["id"]][:2] == ["(root)", "(thread: spinner)"]
    a.proc.stdin.write("\n")


def test_one_thread(console, agent, tmp_path):
    a, script, spinner, waiter = launch(agent, tmp_path, "threads")
    a.proc.stdin.write("busy 3\n")
    a.proc.stdin.flush()
    messages = profile(console, a, thread_id=spinner, duration=500)
    assert messages[0].thread_id == spinner
    p = parse(messages)
    check_shape(p)
    assert not by_name(p, "busy_main")
    assert not [n for n in p["nodes"] if n["callFrame"]["functionName"].startswith("(thread")]
    spins = by_name(p, "spin")
    assert spins
    tree = paths(p)
    assert tree[spins[0]["id"]][:2] == ["(root)", "Thread._bootstrap"]


def test_idle(console, agent, tmp_path):
    a, *_ = launch(agent, tmp_path)
    a.proc.stdin.write("sleep 3\n")
    a.proc.stdin.flush()
    p = parse(profile(console, a, thread_id=0, duration=500))
    check_shape(p)
    idle = by_name(p, "(idle)")
    assert idle and idle[0]["callFrame"]["url"] == ""
    assert idle[0]["hitCount"] >= len(p["samples"]) * 0.9


def test_garbage_collector(console, agent, tmp_path):
    a, *_ = launch(agent, tmp_path)
    a.proc.stdin.write("gc 3\n")
    a.proc.stdin.flush()
    p = parse(profile(console, a, thread_id=0, duration=1000))
    check_shape(p)
    gc = by_name(p, "(garbage collector)")
    assert gc and sum(n["hitCount"] for n in gc) > 0
    tree = paths(p)
    # Collections start where objects are made, or in gc.collect().
    # Where any other collection started: the end of its path, and its hits.
    elsewhere = [(tree[n["id"]][-4:], n["hitCount"]) for n in gc
                 if tree[n["id"]][-2] not in ("collect", "Cycle.__init__")]
    assert not elsewhere, elsewhere


def test_one_at_a_time(console, agent, tmp_path):
    a, *_ = launch(agent, tmp_path)
    s = a.session()
    first = console.command(s, "profile", profile={"duration": 1500})
    second = profile(console, a, thread_id=0, duration=100)
    assert len(second) == 1
    assert second[0].common.error.code == 409
    console.wait_event("ExportAsset", lambda e: e.message[0].common.requestId == first)


def test_thread_gone(console, agent, tmp_path):
    a, *_ = launch(agent, tmp_path)
    messages = profile(console, a, thread_id=999999999, duration=100)
    assert len(messages) == 1
    assert messages[0].common.error.code == 410
    assert messages[0].complete
