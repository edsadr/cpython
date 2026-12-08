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

    def type_name(self, t: type) -> str:
        """A heap snapshot's name for an object of type t."""
        from . import _heap

        return _heap.type_name(t)

    def heap_profile_start(self) -> str | None:
        """Starts a heap profile's window: None, or why it can't."""
        from . import _heap

        return _heap.profile_start()

    def heap_profile_stop(self) -> bytes:
        """Ends the window: what is still live, as .heapprofile JSON."""
        from . import _heap

        return _heap.profile_stop()

    def heap_sampling_start(self, interval: int, depth: int) -> str | None:
        """Starts heap sampling: None, or why it can't. 0 leaves interval
        or depth to the agent."""
        from . import _heap

        return _heap.sampling_start(interval, depth)

    def heap_sampling_stop(self) -> bytes:
        """Ends it: the sampled allocations still live, as .heapprofile JSON."""
        from . import _heap

        return _heap.sampling_stop()

    def heap_profile_abort(self) -> None:
        # Only if a profile could have started: no import at exit otherwise.
        heap = sys.modules.get(__package__ + "._heap")
        if heap is not None:
            heap.profile_abort()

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
