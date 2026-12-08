"""Heap snapshots: the object graph, streamed as Assets that make up one
document in V8's .heapsnapshot layout. Mirrors N|Solid's
test-grpc-snapshot.mjs where the Python agent behaves the same: the format,
the metadata, redaction, disableSnapshots and assetsEnabled
(test_assets.py)."""

import json
import textwrap

from google.protobuf import struct_pb2

APP = textwrap.dedent(r"""
    import sys

    class Leaky:
        def __init__(self, i):
            self.i = i

    class Node:
        __slots__ = ("next",)

        def __init__(self, nxt):
            self.next = nxt

    def make(n):
        def inner():
            return n
        return inner

    keep = [Leaky(i) for i in range(3000)]
    chain = None
    for _ in range(100):
        chain = Node(chain)
    registry = {"user-%d" % i: Leaky(-i) for i in range(50)}
    secrets = ["secret-%d" % i for i in range(20)]
    odd = 'q"b\\n\nl\x01e\U0001F600s\ud800'
    long = "x" * 5000
    closure = make(7)
    print("ready", flush=True)
    sys.stdin.readline()
""")

NODE_FIELDS = ["type", "name", "id", "self_size", "edge_count", "detachedness"]
EDGE_FIELDS = ["type", "name_or_index", "to_node"]


class Graph:
    """A parsed snapshot: nodes as (type, name, id, self_size), edges as
    (type, name or index, target node's index), by node."""

    def __init__(self, doc: dict):
        meta = doc["snapshot"]["meta"]
        assert meta["node_fields"] == NODE_FIELDS
        assert meta["edge_fields"] == EDGE_FIELDS
        node_types, edge_types = meta["node_types"][0], meta["edge_types"][0]
        nodes, edges, strings = doc["nodes"], doc["edges"], doc["strings"]
        nf, ef = len(NODE_FIELDS), len(EDGE_FIELDS)
        assert len(nodes) == doc["snapshot"]["node_count"] * nf
        assert len(edges) == doc["snapshot"]["edge_count"] * ef
        self.nodes, self.edges = [], []
        e = 0
        for i in range(0, len(nodes), nf):
            t, name, id_, size, count, detached = nodes[i:i + nf]
            self.nodes.append((node_types[t], strings[name], id_, size))
            out = []
            for _ in range(count):
                et, name, to = edges[e:e + ef]
                e += ef
                assert to % nf == 0 and to // nf < len(nodes) // nf
                et = edge_types[et]
                out.append((et, name if et in ("element", "hidden") else strings[name], to // nf))
            self.edges.append(out)
        assert e == len(edges)

    def named(self, name: str) -> list[int]:
        return [i for i, n in enumerate(self.nodes) if n[1] == name]

    def unreached(self) -> int:
        """Nodes the root doesn't reach without weak edges."""
        seen = {0}
        stack = [0]
        while stack:
            for et, _, to in self.edges[stack.pop()]:
                if et != "weak" and to not in seen:
                    seen.add(to)
                    stack.append(to)
        return len(self.nodes) - len(seen)


def launch(agent, tmp_path, **env):
    script = tmp_path / "snapshot_app.py"
    script.write_text(APP)
    a = agent(code=f"import runpy; runpy.run_path({str(script)!r}, run_name='__main__')", **env)
    assert a.proc.stdout.readline().strip() == "ready"
    return a


def snapshot(console, session, **args):
    args.setdefault("thread_id", 0)
    rid = console.command(session, "snapshot", profile=args)
    ev = console.wait_event("ExportAsset", lambda e: e.message[0].common.requestId == rid, 60)
    return ev.message


def parse(messages) -> Graph:
    assert messages[-1].complete
    assert not any(m.common.HasField("error") for m in messages)
    return Graph(json.loads(b"".join(m.data for m in messages)))


def test_snapshot_is_a_heapsnapshot_of_the_object_graph(console, agent, tmp_path):
    a = launch(agent, tmp_path)
    meta = struct_pb2.Struct()
    meta.update({"reason": "conformance"})
    messages = snapshot(console, a.session(), metadata=meta, heap_snapshot={"redacted": False})
    first, last = messages[0], messages[-1]
    assert first.format == "v8.heapsnapshot"
    assert first.common.command == "snapshot"
    assert dict(first.metadata) == {"reason": "conformance"}
    assert last.end_ts >= last.start_ts > 0
    g = parse(messages)

    # Synthetic roots first; every node reached from them.
    assert [n[:2] for n in g.nodes[:3]] == [
        ("synthetic", ""), ("synthetic", "(modules)"), ("synthetic", "(other roots)")]
    assert g.unreached() == 0
    ids = [n[2] for n in g.nodes]
    assert len(set(ids)) == len(ids)
    modules = {name: to for _, name, to in g.edges[1]}
    assert g.nodes[modules["sys"]][:2] == ("object", "module")

    # Objects by their types, as the census names them, with sizes.
    leaky = g.named("__main__.Leaky")
    assert len(leaky) == 3050
    assert all(g.nodes[i][0] == "object" and g.nodes[i][3] > 0 for i in leaky)
    # An instance's attributes, kept without a __dict__, are its properties.
    edges = {name: (et, g.nodes[to]) for et, name, to in g.edges[leaky[0]]}
    assert edges["i"][0] == "property"
    assert edges["i"][1][:2] == ("number", "int")
    assert edges["__class__"][0] == "internal"
    assert edges["__class__"][1][:2] == ("object", "type")
    # __slots__ too.
    node = g.named("__main__.Node")
    assert len(node) == 100
    assert sum(1 for i in node for et, name, to in g.edges[i]
               if (et, name) == ("property", "next") and g.nodes[to][1] == "__main__.Node") == 99
    # A dict's str keys name its entries; a list's are elements.
    registry = [i for i in g.named("dict")
                if any(name == "user-7" for et, name, _ in g.edges[i] if et == "property")]
    assert len(registry) == 1
    assert all(g.nodes[to][1] == "__main__.Leaky"
               for et, _, to in g.edges[registry[0]] if et == "property")
    leaky_set = set(leaky)
    keep = [i for i in g.named("list")
            if sum(1 for et, _, to in g.edges[i] if et == "element" and to in leaky_set) == 3000]
    assert len(keep) == 1
    assert [name for et, name, _ in g.edges[keep[0]] if et == "element"] == list(range(3000))
    # str contents, cut at 1,024 characters; functions and code by name.
    assert g.named("secret-7")
    assert g.named("q\"b\\n\nl\x01e\U0001F600s\ud800")
    assert g.named("x" * 1024)
    inner = sorted(g.nodes[i][0] for i in g.named("make.<locals>.inner"))
    assert inner == ["closure", "code", "string"]  # and the name itself
    a.finish()


def test_redacted_snapshots_leave_out_strings(console, agent, tmp_path):
    a = launch(agent, tmp_path)
    s = a.session()
    for args, env in (({"redacted": True}, None), ({"redacted": False}, {"redactSnapshots": True})):
        if env:
            console.reply(s, "reconfigure", "ExportReconfigure", reconfigure=env)
        g = parse(snapshot(console, s, heap_snapshot=args))
        assert not g.named("secret-7")
        assert all(n[1] == "(redacted)" for n in g.nodes if n[0] == "string")
        # Keys that are data, not identifiers, are redacted; attribute names
        # aren't.
        registry = [i for i in g.named("dict")
                    if sum(1 for et, name, to in g.edges[i] if et == "property"
                           and g.nodes[to][1] == "__main__.Leaky") == 50]
        assert len(registry) == 1
        assert {name for et, name, _ in g.edges[registry[0]] if et == "property"} == {"(redacted)"}
        leaky = g.named("__main__.Leaky")[0]
        assert "i" in {name for et, name, _ in g.edges[leaky] if et == "property"}
        assert g.unreached() == 0
    a.finish()


def test_snapshots_disabled(console, agent):
    a = agent(NSOLID_DISABLE_SNAPSHOTS="1")
    s = a.session()
    metadata = struct_pb2.Struct()
    metadata.update({"reason": "audit-request"})
    messages = snapshot(console, s, metadata=metadata, heap_snapshot={})
    assert len(messages) == 1
    assert messages[0].complete
    assert messages[0].common.error.code == 500
    assert messages[0].common.error.message == "Heap Snapshots disabled(1004)"
    assert messages[0].metadata == metadata
    a.finish()


def test_snapshot_is_for_thread_0(console, agent):
    a = agent()
    messages = snapshot(console, a.session(), thread_id=12345, heap_snapshot={})
    assert len(messages) == 1
    assert messages[0].common.error.code == 400
    assert messages[0].complete
