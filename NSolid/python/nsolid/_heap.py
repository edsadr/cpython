"""The Console's heap commands: heap_census (live objects counted and sized
by type), snapshot (the object graph), heap_profile (tracemalloc's live
allocations over a window) and heap_sampling (the allocator hook's
samples). The native code (src/_nsolid/py/heap.cc, snapshot.cc,
heapsample.cc) counts, walks and samples; this names what it found and
writes the JSON the Console stores.

The census names types and their modules, never an object's contents, so it
is the same whether the request asks for a redacted one or not. The snapshot
(snapshot(), src/_nsolid/py/snapshot.cc) names str contents and dict keys
too, unless redacted.
"""

from __future__ import annotations

import json
import sys
import time

FORMAT = "cpython.heapcensus"
VERSION = 1
# Types listed when the request leaves it to the agent; the rest are summed.
DEFAULT_MAX_TYPES = 200
MAX_TYPES = 10_000

# Read through type's own descriptors: a metaclass's __getattribute__ is the
# application's code, and the census runs none.
_qualname = type.__dict__["__qualname__"].__get__
_module = type.__dict__["__module__"].__get__
_name = type.__dict__["__name__"].__get__


def type_name(t: type) -> str:
    """module.qualname, or the bare name for builtins."""
    try:
        name = _qualname(t)
    except Exception:
        name = _name(t)
    try:
        module = _module(t)
    except Exception:
        module = None
    if not isinstance(module, str) or module == "builtins":
        return name
    return f"{module}.{name}"


def census(max_types: int = 0) -> dict:
    """The census as a dict: types largest first, the ones past max_types summed."""
    import _nsolid

    limit = max_types if max_types > 0 else DEFAULT_MAX_TYPES
    limit = min(limit, MAX_TYPES)
    taken_at = time.time()
    started = time.perf_counter()
    rows, tracked, untracked = _nsolid._heap_census()
    duration = time.perf_counter() - started
    # Two types can share a name, a class defined twice for one: one row.
    by_name: dict[str, list[int]] = {}
    for t, count, size in rows:
        n = by_name.setdefault(type_name(t), [0, 0])
        n[0] += count
        n[1] += size
    del rows
    ranked = sorted(by_name.items(), key=lambda kv: (-kv[1][1], -kv[1][0], kv[0]))
    kept, rest = ranked[:limit], ranked[limit:]
    return {
        "format": FORMAT,
        "version": VERSION,
        "takenAt": round(taken_at * 1000),
        "durationMs": round(duration * 1000, 3),
        "python": "{}.{}.{}".format(*sys.version_info[:3]),
        "objects": tracked + untracked,
        "bytes": sum(size for _, (_, size) in ranked),
        "tracked": tracked,
        "untracked": untracked,
        "types": [{"name": name, "count": count, "size": size} for name, (count, size) in kept],
        "rest": {
            "types": len(rest),
            "count": sum(count for _, (count, _) in rest),
            "size": sum(size for _, (_, size) in rest),
        },
    }


def census_json(max_types: int = 0) -> bytes:
    return json.dumps(census(max_types), separators=(",", ":")).encode()


# --- Heap snapshots: the object graph ----------------------------------------
#
# The Console's snapshot: every object the census counts, and what refers to
# what, in V8's .heapsnapshot layout (src/_nsolid/py/snapshot.h says what
# becomes a node and how edges are named). Objects are named by their types,
# as the census names them. The agent writes it from native code
# (Provider.type_name names the types); this is the same for tests.


def snapshot(redacted: bool) -> bytes:
    """The heap snapshot's JSON: str contents and dict keys that aren't
    identifiers say "(redacted)" if redacted."""
    import _nsolid

    return _nsolid._heap_snapshot(redacted, type_name)


# --- Heap profiles: tracemalloc over a window --------------------------------
#
# The Console's heap_profile: tracemalloc traces every allocation from the
# start of the window, and at its end the ones still live, by the stack that
# made them, become V8's sampling heap profile (.heapprofile), which the
# Console reads as it reads Node.js heap sampling. Nothing is sampled: every
# live allocation is in it.

PROFILE_FORMAT = "v8.heapprofile"
# Frames tracemalloc keeps per allocation, the most recent ones.
PROFILE_FRAMES = 64

_profiling = False


def profile_start(frames: int = PROFILE_FRAMES) -> str | None:
    """Starts tracemalloc for a heap profile: None, or why it can't."""
    global _profiling
    import tracemalloc

    if _profiling:
        return "a heap profile is running"
    if tracemalloc.is_tracing():
        return "the application traces allocations with tracemalloc itself"
    tracemalloc.start(frames)
    _profiling = True
    return None


def profile_abort() -> None:
    """Stops a heap profile's tracing, if one runs, for nothing."""
    global _profiling
    if _profiling:
        _profiling = False
        import tracemalloc

        tracemalloc.stop()


def profile_stop() -> bytes:
    """Ends the window: what is still live, as .heapprofile JSON."""
    global _profiling
    import tracemalloc

    if not _profiling:
        raise RuntimeError("no heap profile is running")
    _profiling = False
    if not tracemalloc.is_tracing():
        raise RuntimeError("the application stopped tracemalloc during the heap profile")
    traces = live_traces(stop=True)
    return json.dumps(sampling_profile(traces), separators=(",", ":")).encode()


def live_traces(stop: bool = False) -> list[tuple[tuple, int]]:
    """What tracemalloc traces, by stack: (frames oldest first, each
    (filename, lineno); live bytes). stop: tracemalloc stops once it has
    handed them over, before they are grouped, so the grouping's own
    allocations are not traced.

    Grouped here rather than by Snapshot.statistics(), which takes seconds
    for a million objects: the traces of one stack share one tuple, so they
    group by its identity."""
    import tracemalloc

    snapshot = None
    try:
        try:
            import _tracemalloc

            raw = _tracemalloc._get_traces()  # (domain, size, frames, total frames)
        except (ImportError, AttributeError):
            raw, snapshot = None, tracemalloc.take_snapshot()
    finally:
        if stop:
            tracemalloc.stop()
    if snapshot is not None:
        stats = snapshot.statistics("traceback")
        return [(tuple((f.filename, f.lineno) for f in s.traceback), s.size) for s in stats]
    by_stack: dict[int, list] = {}
    for trace in raw:
        stack, size = trace[2], trace[1]
        entry = by_stack.get(id(stack))
        if entry is None:
            by_stack[id(stack)] = [stack, size]
        else:
            entry[1] += size
    del raw
    # _tracemalloc keeps the most recent frame first.
    return [(stack[::-1], size) for stack, size in by_stack.values()]


_AGENT_DIR = __file__.rsplit("/", 1)[0] + "/"
# The agent's own entry points that run an application's code: their stacks stay.
_AGENT_RUNS_APPS = {_AGENT_DIR + "cli.py", _AGENT_DIR + "__main__.py"}


def _agent_work(frames) -> bool:
    """An allocation the agent's worker made: its oldest frame is the agent's."""
    oldest = frames[0][0] if frames else ""
    return oldest.startswith(_AGENT_DIR) and oldest not in _AGENT_RUNS_APPS


def sampling_profile(traces) -> dict:
    """live_traces() as V8's SamplingHeapProfile: a call tree, oldest frame
    first, each node's selfSize the live bytes its function allocated there.
    Frames are named as CPU profiles name them: the function's qualified
    name, its file, and its first line (0-based)."""
    functions = _Functions()
    scripts: dict[str, int] = {}
    root = _Node(0, "(root)", "", -1, "0")
    nodes = [root]
    for frames, size in traces:
        if _agent_work(frames):
            continue
        node = root
        outer = None
        for frame in frames:
            name, first = functions.lookup(frame[0], frame[1], outer)
            outer = frame
            key = (name, frame[0], first)
            child = node.children.get(key)
            if child is None:
                script = scripts.setdefault(frame[0], len(scripts) + 1)
                child = _Node(len(nodes), name, frame[0], first - 1, str(script))
                nodes.append(child)
                node.children[key] = child
            node = child
        node.self_size += size
    return {"head": root.json(), "samples": []}


# --- Heap sampling: the allocator hook --------------------------------------
#
# The Console's heap_sampling: src/_nsolid/py/heapsample.cc samples
# allocations as Python makes them, a sample every interval bytes on
# average, and keeps each sampled block until it is freed. At the end the
# ones still live, each standing for about interval bytes, become the same
# .heapprofile as a heap profile's.

SAMPLING_INTERVAL = 512 * 1024  # N|Solid's default
SAMPLING_DEPTH = 16  # N|Solid's default
SAMPLING_MAX_DEPTH = 128


def sampling_start(interval: int = 0, depth: int = 0) -> str | None:
    """Starts heap sampling: None, or why it can't. 0 leaves either to the
    agent's defaults."""
    import tracemalloc

    import _nsolid

    if tracemalloc.is_tracing():
        # Started first, tracemalloc would take the hook out when it stops.
        return "tracemalloc traces allocations now, so heap sampling can't start"
    interval = interval if interval > 0 else SAMPLING_INTERVAL
    depth = min(depth if depth > 0 else SAMPLING_DEPTH, SAMPLING_MAX_DEPTH)
    return _nsolid._heap_sampling_start(interval, depth)


def sampling_stop() -> bytes:
    """Ends it: what the samples still live stand for, as .heapprofile JSON."""
    import tracemalloc

    import _nsolid

    nodes, samples, replaced = _nsolid._heap_sampling_stop()
    # tracemalloc started since wraps the hook, and gives it back when it
    # stops: frees still reach it. Anything else may have dropped it.
    if replaced and not tracemalloc.is_tracing():
        raise RuntimeError("Python's memory allocator was replaced during heap sampling")
    return json.dumps(sampled_profile(nodes, samples), separators=(",", ":")).encode()


def sampling_abort() -> None:
    import _nsolid

    _nsolid._heap_sampling_abort()


def sampled_profile(nodes, samples) -> dict:
    """The sampler's call tree as V8's SamplingHeapProfile. nodes: (parent
    index, code object or None, estimated live bytes), parents first; samples:
    (estimated bytes, node index, ordinal). A subtree with nothing live is
    left out, as V8 leaves it out. Frames are named as CPU profiles name them."""
    totals = [n[2] for n in nodes]
    for i in range(len(nodes) - 1, 0, -1):
        totals[nodes[i][0]] += totals[i]
    root = _Node(0, "(root)", "", -1, "0")
    root.self_size = nodes[0][2] if nodes else 0
    out: list[_Node | None] = [root] + [None] * (len(nodes) - 1)
    scripts: dict[str, int] = {}
    next_id = 1
    for i in range(1, len(nodes)):
        parent, code, self_size = nodes[i]
        if totals[i] == 0 or out[parent] is None:
            continue
        if code is None:
            # Allocated with no Python frame: a thread outside Python, C
            # code between calls, or a subinterpreter.
            name, url, line, script = "(program)", "", -1, "0"
        else:
            url = code.co_filename
            if parent == 0 and url.startswith(_AGENT_DIR) and url not in _AGENT_RUNS_APPS:
                continue  # the agent's own work
            name, line = code.co_qualname, code.co_firstlineno - 1
            script = str(scripts.setdefault(url, len(scripts) + 1))
        node = _Node(next_id, name, url, line, script)
        next_id += 1
        node.self_size = self_size
        out[parent].children[i] = node
        out[i] = node
    kept = [
        {"size": size, "nodeId": out[n].id, "ordinal": ordinal}
        for size, n, ordinal in samples
        if out[n] is not None
    ]
    return {"head": root.json(), "samples": kept}


class _Node:
    __slots__ = ("id", "name", "url", "line", "script", "self_size", "children")

    def __init__(self, id: int, name: str, url: str, line: int, script: str):
        self.id = id + 1
        self.name = name
        self.url = url
        self.line = line
        self.script = script
        self.self_size = 0
        self.children: dict[tuple, _Node] = {}

    def json(self) -> dict:
        # Iterative: a deep tree would pass the recursion limit.
        out = self._shallow()
        stack = [(self, out)]
        while stack:
            node, doc = stack.pop()
            for child in node.children.values():
                c = child._shallow()
                doc["children"].append(c)
                stack.append((child, c))
        return out

    def _shallow(self) -> dict:
        return {
            "callFrame": {
                "functionName": self.name,
                "scriptId": self.script,
                "url": self.url,
                "lineNumber": self.line,
                "columnNumber": -1,
            },
            "selfSize": self.self_size,
            "id": self.id,
            "children": [],
        }


class _Functions:
    """The function a frame is in, from its file's source: tracemalloc keeps
    files and lines only. Named as its code object is (co_qualname), with
    its first line, decorators included (co_firstlineno).

    A line can belong to more than one: a def or class line runs in the scope
    around it, unless that scope just called it there (a class body starting);
    a lambda or a generator expression runs on the lines of the statement
    around it, so it is named only when that statement called it. One
    called from elsewhere, a lambda kept as a callback, is named as the
    function around it."""

    def __init__(self):
        self._scopes: dict[str, list[_Scope]] = {}
        self._found: dict[tuple, tuple[str, int]] = {}

    def lookup(self, filename: str, line: int, outer: tuple[str, int] | None) -> tuple[str, int]:
        """outer: the calling frame's file and line, or None."""
        caller = outer[1] if outer is not None and outer[0] == filename else 0
        key = (filename, line, caller)
        found = self._found.get(key)
        if found is None:
            found = self._found[key] = self._lookup(filename, line, caller)
        return found

    def _lookup(self, filename: str, line: int, caller: int) -> tuple[str, int]:
        scopes = self._scopes.get(filename)
        if scopes is None:
            scopes = self._scopes[filename] = _scopes_of(filename)
        if not scopes and not _has_source(filename):
            return "", 1
        if caller == line:
            # A class body starting, called from its own class line.
            for s in scopes:
                if s.header[0] <= line <= s.header[1]:
                    return s.name, s.first
        # Innermost first: the scopes are sorted by where their body starts.
        for s in reversed(scopes):
            if not s.body[0] <= line <= s.body[1]:
                continue
            if s.inline and not (s.statement[0] <= caller <= s.statement[1]):
                continue
            return s.name, s.first
        return "<module>", 1


class _Scope:
    __slots__ = ("name", "first", "header", "body", "inline", "statement")

    def __init__(self, name, first, header, body, inline=False, statement=(0, -1)):
        self.name = name
        self.first = first  # co_firstlineno
        self.header = header  # the def or class line(s): (from, to), or (0, -1)
        self.body = body  # (from, to)
        self.inline = inline  # a lambda or a generator expression
        self.statement = statement  # the statement around an inline one


def _has_source(filename: str) -> bool:
    import linecache

    return bool(linecache.getlines(filename))


def _scopes_of(filename: str) -> list[_Scope]:
    import ast
    import linecache

    source = "".join(linecache.getlines(filename))
    if not source or len(source) > 4 << 20:
        return []
    try:
        tree = ast.parse(source, filename)
    except (SyntaxError, ValueError, RecursionError, MemoryError):
        return []
    scopes: list[_Scope] = []
    # (node, qualname prefix, the statement around it)
    stack = [(tree, "", (0, -1))]
    while stack:
        node, prefix, statement = stack.pop()
        for child in ast.iter_child_nodes(node):
            if isinstance(child, ast.stmt):
                around = (child.lineno, child.end_lineno or child.lineno)
            else:
                around = statement
            if isinstance(child, (ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef)):
                name = prefix + child.name
                first = min([child.lineno] + [d.lineno for d in child.decorator_list])
                end = child.end_lineno or child.lineno
                body = child.body[0].lineno if child.body else child.lineno
                if body > child.lineno:
                    header = (child.lineno, body - 1)
                else:  # all on one line
                    header = (0, -1)
                scopes.append(_Scope(name, first, header, (body, end)))
                inner = "." if isinstance(child, ast.ClassDef) else ".<locals>."
                stack.append((child, name + inner, around))
            elif isinstance(child, (ast.Lambda, ast.GeneratorExp)):
                kind = "<lambda>" if isinstance(child, ast.Lambda) else "<genexpr>"
                name = prefix + kind
                span = (child.lineno, child.end_lineno or child.lineno)
                scopes.append(_Scope(name, child.lineno, (0, -1), span, True, around))
                stack.append((child, name + ".<locals>.", around))
            else:
                stack.append((child, prefix, around))
    scopes.sort(key=lambda s: (s.body[0], -s.body[1]))
    return scopes
