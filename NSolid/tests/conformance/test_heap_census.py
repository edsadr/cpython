"""The heap census: live objects by type, streamed as Assets that make up
one cpython.heapcensus JSON document. N|Solid's agents have no such command;
the Console asks Python agents for it in place of a heap snapshot."""

import json
import textwrap

from google.protobuf import struct_pb2

APP = textwrap.dedent("""\
    import gc, json, sys

    class Leaky:
        def __init__(self, i):
            self.i = i

    class Node:
        __slots__ = ("next",)

        def __init__(self, nxt):
            self.next = nxt

    class Sized:
        def __sizeof__(self):
            raise RuntimeError("the census must not call this")

    keep = [Leaky(i) for i in range(3000)]
    chain = None
    for _ in range(1500):
        chain = Node(chain)
    sized = [Sized() for _ in range(10)]
    names = ["name-%d" % i for i in range(5000)]
    counts = {}
    for o in gc.get_objects():
        name = type(o).__qualname__
        if name in ("Leaky", "Node", "Sized"):
            counts[name] = counts.get(name, 0) + 1
    print(json.dumps(counts), flush=True)
    sys.stdin.readline()
""")


def launch(agent, tmp_path):
    script = tmp_path / "census_app.py"
    script.write_text(APP)
    a = agent(code=f"import runpy; runpy.run_path({str(script)!r}, run_name='__main__')")
    return a, json.loads(a.proc.stdout.readline())


def census(console, a, **args):
    args.setdefault("thread_id", 0)
    rid = console.command(a.session(), "heap_census", profile=args)
    ev = console.wait_event("ExportAsset", lambda e: e.message[0].common.requestId == rid, 30)
    return ev.message


def parse(messages) -> dict:
    assert messages[-1].complete
    assert not any(m.common.HasField("error") for m in messages)
    return json.loads(b"".join(m.data for m in messages))


def test_census_counts_live_objects_by_type(console, agent, tmp_path):
    a, gc_counts = launch(agent, tmp_path)
    meta = struct_pb2.Struct()
    meta.update({"reason": "conformance"})
    messages = census(console, a, metadata=meta, heap_census={"max_types": 40})
    first, last = messages[0], messages[-1]
    assert first.format == "cpython.heapcensus"
    assert first.common.command == "heap_census"
    assert dict(first.metadata) == {"reason": "conformance"}
    assert last.end_ts >= last.start_ts > 0
    doc = parse(messages)
    assert doc["format"] == "cpython.heapcensus"
    assert doc["version"] == 1
    types = {t["name"]: t for t in doc["types"]}
    # The collector's objects, as gc.get_objects() sees them.
    assert types["__main__.Leaky"]["count"] == gc_counts["Leaky"] == 3000
    assert types["__main__.Node"]["count"] == gc_counts["Node"] == 1500
    # And the untracked ones they hold: the 5000 names at least.
    assert types["str"]["count"] >= 5000
    assert types["str"]["size"] >= 5000 * len("name-0000")
    # A Python __sizeof__ isn't called: the type's basic size stands in.
    sized = types.get("__main__.Sized")
    assert sized is None or sized["count"] == 10
    # Largest first; the rest summed.
    sizes = [t["size"] for t in doc["types"]]
    assert sizes == sorted(sizes, reverse=True)
    assert len(doc["types"]) <= 40
    assert doc["objects"] == doc["tracked"] + doc["untracked"]
    assert doc["objects"] == sum(t["count"] for t in doc["types"]) + doc["rest"]["count"]
    assert doc["bytes"] == sum(sizes) + doc["rest"]["size"]
    assert doc["tracked"] >= 4500
    a.finish()


def test_census_lists_200_types_unless_asked(console, agent, tmp_path):
    a, _ = launch(agent, tmp_path)
    doc = parse(census(console, a, heap_census={}))
    assert len(doc["types"]) == min(200, len(doc["types"]) + doc["rest"]["types"])
    few = parse(census(console, a, heap_census={"max_types": 3}))
    assert len(few["types"]) == 3
    assert few["rest"]["types"] > 0
    a.finish()


MATCH = textwrap.dedent("""\
    import collections, gc, json, _nsolid

    gc.disable()
    rows, tracked, untracked = _nsolid._heap_census()
    objects = gc.get_objects()
    seen = collections.Counter(map(type, objects))
    counted = {t: c for t, c, _ in rows}
    # What the lines between the census and gc.get_objects() made.
    ours = {list: 2, tuple: len(rows) + 1, dict: 2}
    # Never fewer than gc.get_objects(); more where a type has untracked
    # objects too (str, static types, frozensets of str), but not for classes
    # defined in Python, whose objects the collector always tracks.
    heap_type = 1 << 9
    diff = {t.__qualname__: (counted.get(t, 0), n) for t, n in seen.items()
            if t not in ours and (counted.get(t, 0) < n
                                  or (t.__flags__ & heap_type and counted[t] != n))}
    floor = all(counted.get(t, 0) + made >= seen[t] for t, made in ours.items())
    # gc.get_objects() also has the rows, and the lines' own few objects.
    made = len(objects) - 1 - tracked
    # It leaves out the permanent generation (gc.freeze(), and the objects
    # 3.12 freezes at startup), which later 3.12 releases also walk for the
    # census, as 3.13 and later would.
    frozen = gc.get_freeze_count()
    print(json.dumps({"diff": diff, "floor": floor, "made": made, "frozen": frozen,
                      "rows": len(rows)}))
""")


def test_census_counts_match_gc_get_objects(agent):
    a = agent(code=MATCH)
    code, out, err = a.finish()
    assert code == 0, err
    doc = json.loads(out)
    assert doc["diff"] == {}
    assert doc["floor"]
    made = (doc["made"], doc["made"] + doc["frozen"])
    assert any(0 <= m <= doc["rows"] + 5 for m in made), doc


def test_census_is_for_thread_0(console, agent):
    a = agent()
    messages = census(console, a, thread_id=12345, heap_census={})
    assert len(messages) == 1
    assert messages[0].common.error.code == 400
    assert messages[0].complete
