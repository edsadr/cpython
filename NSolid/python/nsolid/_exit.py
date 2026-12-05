"""How the process ends, for the exit event.

On upstream CPython the exit code can't be read; an uncaught exception's
can (1), and an unhandled KeyboardInterrupt ends the process by SIGINT. The
NodeSource build tells the agent the exit code at finalization.
"""

from __future__ import annotations

import sys

_installed = False
_SIGINT = 2  # Linux's and macOS's; signal.SIGINT, without importing signal


def _record(exc_type, exc, tb) -> None:
    import _nsolid  # loaded already: the agent's

    try:
        if exc_type is not None and issubclass(exc_type, KeyboardInterrupt):
            # Nothing imported first: on 3.12, a module run from here makes
            # Python forget the KeyboardInterrupt and exit with 1 instead of
            # by SIGINT.
            _nsolid.set_exit_error(_SIGINT, "SIGINT", "KeyboardInterrupt", "")
            return
        # Not at start: it costs milliseconds to import.
        import traceback

        message = "".join(traceback.format_exception_only(exc_type, exc)).strip()
        stack = "".join(traceback.format_exception(exc_type, exc, tb))
        _nsolid.set_exit_error(1, "", message, stack)
    except Exception:  # noqa: BLE001
        pass


def install(hooks: dict) -> None:
    global _installed
    if _installed:
        return
    _installed = True
    previous = sys.excepthook

    def excepthook(exc_type, exc, tb):
        _record(exc_type, exc, tb)
        previous(exc_type, exc, tb)

    sys.excepthook = excepthook
    if not hooks.get("present"):
        # Registered first, so it runs last: after the application's own
        # atexit callbacks, which may still log or trace.
        import atexit

        import _nsolid

        atexit.register(_nsolid._atexit)
