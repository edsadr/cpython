"""Running code when a module is first imported, without importing it.

The agent hooks logging and OpenTelemetry, but importing either at start
would cost every process milliseconds, and many never use them. when_imported()
runs a callback right after the module's own code, or at once if it's
already imported.
"""

from __future__ import annotations

import _thread
import os
import sys

TYPE_CHECKING = False
if TYPE_CHECKING:
    from collections.abc import Callable
    from types import ModuleType

_lock = _thread.allocate_lock()
_waiting: dict[str, list[Callable[[ModuleType], None]]] = {}
_finder: _Finder | None = None


def when_imported(name: str, callback: Callable[[ModuleType], None]) -> None:
    global _finder
    with _lock:
        module = sys.modules.get(name)
        if module is None:
            _waiting.setdefault(name, []).append(callback)
            if _finder is None:
                _finder = _Finder()
            if _finder not in sys.meta_path:
                sys.meta_path.insert(0, _finder)
            return
    _run(name, callback, module)


_DEBUG = os.environ.get("NSOLID_DEBUG", "") not in ("", "0", "false")


def failed(what: str) -> None:
    """For the hooks, which never let an error reach the application: with
    NSOLID_DEBUG, says what failed, on stderr."""
    if _DEBUG:
        import traceback

        sys.stderr.write(f"NSOLID {os.getpid()}: {what} failed:\n{traceback.format_exc()}")


def _run(name: str, callback: Callable[[ModuleType], None], module: ModuleType) -> None:
    try:
        callback(module)
    except Exception as e:  # noqa: BLE001
        sys.stderr.write(f"N|Solid warning: can't hook {name}: {e}\n")


class _Finder:
    """First on sys.meta_path: finds nothing itself, but wraps the loader the
    other finders return for a module someone waits on."""

    def find_spec(self, fullname, path=None, target=None):
        if fullname not in _waiting:
            return None
        for finder in sys.meta_path:
            if finder is self:
                continue
            find = getattr(finder, "find_spec", None)
            if find is None:
                continue
            spec = find(fullname, path, target)
            if spec is not None:
                break
        else:
            return None
        if spec.loader is not None and hasattr(spec.loader, "exec_module"):
            spec.loader = _Loader(spec.loader, fullname)
        return spec


class _Loader:
    """The real loader, plus the callbacks once the module has run."""

    def __init__(self, loader, name: str):
        self._loader = loader
        self._name = name

    def create_module(self, spec):
        return self._loader.create_module(spec)

    def exec_module(self, module):
        self._loader.exec_module(module)
        # Gone from the module once it has run.
        module.__loader__ = self._loader
        if getattr(module, "__spec__", None) is not None:
            module.__spec__.loader = self._loader
        with _lock:
            callbacks = _waiting.pop(self._name, [])
            if not _waiting and _finder in sys.meta_path:
                sys.meta_path.remove(_finder)
        for callback in callbacks:
            _run(self._name, callback, module)

    def __getattr__(self, name):
        return getattr(self._loader, name)
