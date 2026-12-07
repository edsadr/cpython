"""Starting the agent: from nsolid.pth or nsolid.start at interpreter start,
from the NodeSource CPython build's hook, from nsolid-run, or from
nsolid.start(). Each path ends in start(), which runs once.

Importing this module must stay cheap: Python 3.15 imports it at every start
to resolve nsolid.start's entry point, agent or not.
"""

from __future__ import annotations

import _thread
import os
import sys

_STARTED: str | None = None
# Two threads may start the agent at once: one does, the other gets its id.
_LOCK = _thread.allocate_lock()


def maybe_start() -> None:
    """Starts the agent if the environment asks for it. Never raises: the
    application runs without the agent rather than not at all."""
    if sys.flags.ignore_environment:
        return
    if not (os.environ.get("NSOLID_GRPC") or os.environ.get("NSOLID_SAAS")):
        return
    try:
        start(None)
    except Exception as e:  # noqa: BLE001
        sys.stderr.write(f"N|Solid warning: the agent didn't start: {e}\n")


def start_from_interpreter() -> None:
    """The NodeSource build's hook, before site is imported."""
    start(None)


def start(overrides: dict | None) -> str:
    with _LOCK:
        return _start(overrides)


def _start(overrides: dict | None) -> str:
    global _STARTED
    if _STARTED is not None:
        return _STARTED
    import _nsolid

    from . import _config, _exit, _logs, _loops, _provider, _runtime, _tracing

    config = _config.build(overrides)
    log_level = config.get("logLevel")
    _logs.parse_level(log_level)  # a bad value fails the start, as other keys do
    runtime = _runtime.info()
    agent_id = _nsolid.start(config, runtime, _provider.Provider())
    _exit.install(hooks=_nsolid.hooks())
    _logs.install(log_level)
    _tracing.install()
    _loops.install()
    _STARTED = agent_id
    os.register_at_fork(
        before=_nsolid._before_fork,
        after_in_parent=_nsolid._after_fork_parent,
        after_in_child=_after_fork_child,
    )
    return agent_id


def _after_fork_child() -> None:
    """A forked child is a new process: a new agent, with a new id."""
    global _STARTED
    import _nsolid

    new_id = _nsolid._after_fork_child()
    if new_id is not None:
        _STARTED = new_id
