"""asyncio's event loops, timed through sys.monitoring (PEP 669).

Once asyncio is imported, the agent takes sys.monitoring's tool id 3 or 4,
whichever is free, and asks for two events on two kinds of functions only:
PY_START and PY_RETURN on Handle._run, which runs every callback a loop
runs, a task's steps included, and on the selectors' select(), where a loop
waits for I/O. PY_UNWIND, an exception leaving a function, can only be
asked for every function; the agent's callback returns at once for those
not its own. The callbacks are _nsolid's, in C: they read the clock and
write a few numbers, and the agent's own thread does the rest.

uvloop's loops run neither function, and aren't timed. Neither are loops
when both tool ids are taken.
"""

from __future__ import annotations

import sys

_tool: int | None = None
_codes: tuple = ()


def install() -> None:
    if not hasattr(sys, "monitoring"):
        return
    from . import _imports

    _imports.when_imported("asyncio", _hook)


def _hook(asyncio) -> None:
    global _tool, _codes
    import selectors
    import threading

    import _nsolid

    monitoring = sys.monitoring
    for tool in (3, 4):
        if monitoring.get_tool(tool) is None:
            break
    else:
        from . import _imports

        if _imports._DEBUG:
            sys.stderr.write("N|Solid: asyncio isn't timed: sys.monitoring's tool ids 3 and 4 "
                             "are taken\n")
        return
    run = asyncio.events.Handle._run.__code__
    selects = []
    for name in ("SelectSelector", "PollSelector", "EpollSelector", "DevpollSelector",
                 "KqueueSelector"):
        cls = getattr(selectors, name, None)
        select = getattr(cls, "select", None)
        code = getattr(select, "__code__", None)
        if code is not None and code not in selects:
            selects.append(code)
    monitoring.use_tool_id(tool, "N|Solid")
    _nsolid._loop_codes(run, tuple(selects), threading.main_thread().ident)
    events = monitoring.events
    monitoring.register_callback(tool, events.PY_START, _nsolid._loop_start)
    monitoring.register_callback(tool, events.PY_RETURN, _nsolid._loop_return)
    monitoring.register_callback(tool, events.PY_UNWIND, _nsolid._loop_unwind)
    _tool = tool
    _codes = (run, *selects)
    config = _nsolid.config()
    apply(bool(config and config.get("asyncioTracking")))


def apply(on: bool) -> None:
    """Switches the events on or off: from _hook, and from the agent's
    worker when asyncioTracking changes."""
    if _tool is None:
        return
    import _nsolid

    monitoring = sys.monitoring
    events = monitoring.events
    # Off first, so no callback runs half counted.
    _nsolid._loop_enable(False)
    local = events.PY_START | events.PY_RETURN if on else events.NO_EVENTS
    for code in _codes:
        monitoring.set_local_events(_tool, code, local)
    monitoring.set_events(_tool, events.PY_UNWIND if on else events.NO_EVENTS)
    if on:
        _nsolid._loop_enable(True)
