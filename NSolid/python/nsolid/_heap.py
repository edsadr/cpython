"""The heap census: live objects counted and sized by type, for the Console's
heap_census command. The native walk (src/_nsolid/py/heap.cc) counts; this
names the types and writes the JSON the Console stores.

The census names types and their modules, never an object's contents, so it
is the same whether the request asks for a redacted one or not.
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
        "python": "%d.%d.%d" % sys.version_info[:3],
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
