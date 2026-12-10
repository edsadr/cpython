"""N|Solid's agent for Python.

The agent starts by itself when an NSOLID_* variable says where the N|Solid
Console is (NSOLID_GRPC or NSOLID_SAAS): installing the package is enough.
This module is for applications that want to start it from code, or to read
and change its configuration::

    import nsolid
    nsolid.start(grpc="localhost:47051", app="billing", tags=["prod"])
"""

from __future__ import annotations

# typing costs about 10 ms to import: only for type checkers.
TYPE_CHECKING = False
if TYPE_CHECKING:
    from typing import Any

    from ._version import __version__

__all__ = ["__version__", "start", "stop", "agent_id", "config", "update_config", "status"]


def start(**config: Any) -> str:
    """Starts the agent, once, and returns its id.

    Keyword arguments override the NSOLID_* environment and pyproject.toml's
    [tool.nsolid] table, with N|Solid's names: grpc, saas, app, appVersion,
    tags, interval, hostname, env and the rest. A second call returns the
    running agent's id and changes nothing: use update_config().
    """
    from . import _bootstrap

    return _bootstrap.start(config)


def stop() -> None:
    """Stops the agent. It sends no exit event: the process isn't exiting."""
    import _nsolid

    _nsolid.stop()


def agent_id() -> str | None:
    """The running agent's id, or None."""
    import _nsolid

    return _nsolid.agent_id()


def config() -> dict[str, Any] | None:
    """The running agent's configuration, or None."""
    import _nsolid

    from . import _logs

    c = _nsolid.config()
    if c is not None:
        c["logLevel"] = _logs.level_name()
    return c


def update_config(**patch: Any) -> None:
    """Changes the running agent's configuration, as a JSON merge patch:
    a key set to None goes back to its default."""
    import _nsolid

    from . import _logs

    if "logLevel" not in patch:
        _nsolid.patch(patch)
        return
    # The Python side's own key: checked first, so a bad patch changes nothing.
    level = patch.pop("logLevel")
    _logs.parse_level(level)
    if _nsolid.agent_id() is None:
        raise RuntimeError("the agent isn't running")
    if patch:
        _nsolid.patch(patch)
    _logs.set_level(level)


def status() -> dict[str, Any] | None:
    """Whether the agent is connected, and what it sent; None when stopped."""
    import _nsolid

    return _nsolid.status()


def __getattr__(name: str) -> Any:
    # The version comes from the native module, which starts gRPC, or from
    # importlib.metadata, which takes tens of milliseconds to import: only
    # when asked, never at start.
    if name == "__version__":
        from ._version import __version__

        return __version__
    raise AttributeError(f"module {__name__!r} has no attribute {name!r}")
