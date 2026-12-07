"""What the agent's Python worker asks for: called on the agent's own
thread, with a thread state, never on the application's threads."""

from __future__ import annotations

import sys


class Provider:
    def packages(self) -> list[dict]:
        from . import inventory

        return inventory.packages()

    def heap_census(self, max_types: int) -> bytes:
        """Live objects by type, as cpython.heapcensus JSON."""
        from . import _heap

        return _heap.census_json(max_types)

    def source_code(self, path: str) -> bytes | None:
        """A Python source file's bytes, only if this process loaded it."""
        if not path.endswith(".py"):
            return None
        loaded = {getattr(m, "__file__", None) for m in list(sys.modules.values())}
        import linecache

        if path not in loaded and path not in linecache.cache:
            return None
        with open(path, "rb") as f:
            return f.read()
