"""Python's log records, for the Console as OTLP log records.

Records are taken as a logger hands them to its handlers (Logger.callHandlers),
after the logger's level and filters: the agent adds no handler, so the
application's handlers, levels and basicConfig() work as they did. A record
goes to the Console when its level is at least logLevel (NSOLID_LOG_LEVEL):
WARNING unless set, off for none. A record the application's loggers drop
(below their level, filtered, disabled) is never sent: NSOLID_LOG_LEVEL=info
sends INFO records only from loggers the application set to INFO.

Each record carries its logger's name as the instrumentation scope, where it
was logged (code.*), its thread, its exception (exception.*), the extra
fields it was given, and the active OpenTelemetry span's ids, if any.
"""

from __future__ import annotations

import _thread
import sys

import _nsolid

from . import _imports

DEFAULT_LEVEL = 30  # WARNING
OFF = 1 << 30

_threshold = DEFAULT_LEVEL
_local = _thread._local()
_installed = False

# A LogRecord's own attributes; any other came from extra=.
_STANDARD = frozenset((
    "args", "asctime", "created", "exc_info", "exc_text", "filename", "funcName", "levelname",
    "levelno", "lineno", "message", "module", "msecs", "msg", "name", "pathname", "process",
    "processName", "relativeCreated", "stack_info", "taskName", "thread", "threadName",
))
_NO_IDS = (b"", b"", 0)


def parse_level(value) -> int:
    """A level by name (DEBUG, info...), by number, or off; ValueError otherwise."""
    if value is None:
        return DEFAULT_LEVEL
    if isinstance(value, bool):
        raise ValueError(f"not a log level: {value!r}")
    if isinstance(value, int):
        return value
    text = str(value).strip().upper()
    if text in ("OFF", "NONE", "FALSE", "0"):
        return OFF
    if text.isdigit():
        return int(text)
    names = {"CRITICAL": 50, "FATAL": 50, "ERROR": 40, "WARNING": 30, "WARN": 30,
             "INFO": 20, "DEBUG": 10, "NOTSET": 0}
    if text in names:
        return names[text]
    raise ValueError(f"not a log level: {value!r}")


def level_name() -> str:
    names = {50: "CRITICAL", 40: "ERROR", 30: "WARNING", 20: "INFO", 10: "DEBUG", 0: "NOTSET",
             OFF: "OFF"}
    return names.get(_threshold, str(_threshold))


def set_level(value) -> None:
    global _threshold
    _threshold = parse_level(value)


def install(level) -> None:
    """Sets the level, and takes logging's records from when it's imported."""
    global _installed
    set_level(level)
    if not _installed:
        _installed = True
        _imports.when_imported("logging", _hook)


def severity(levelno: int) -> int:
    """OTLP's severity number for a logging level, as OpenTelemetry's
    LoggingHandler maps it: DEBUG 5, INFO 9, WARNING 13, ERROR 17,
    CRITICAL 21, and the levels between them in the steps between."""
    if levelno <= 0:
        return 0
    if levelno < 10:
        return 1
    if levelno >= 50:
        return 21 + min(levelno - 50, 3)
    return 4 * (levelno // 10) + 1 + min(levelno % 10, 3)


def _hook(logging) -> None:
    original = logging.Logger.callHandlers

    def callHandlers(self, record):
        try:
            if record.levelno >= _threshold and not getattr(_local, "busy", False):
                _send(record)
        except Exception:  # noqa: BLE001
            _imports.failed("sending a log record")
        return original(self, record)

    for attr in ("__module__", "__name__", "__qualname__", "__doc__"):
        setattr(callHandlers, attr, getattr(original, attr))
    callHandlers.__wrapped__ = original
    logging.Logger.callHandlers = callHandlers


def _ids() -> tuple[bytes, bytes, int]:
    trace = sys.modules.get("opentelemetry.trace")
    if trace is None:
        return _NO_IDS
    ctx = trace.get_current_span().get_span_context()
    if not ctx.is_valid:
        return _NO_IDS
    return ctx.trace_id.to_bytes(16, "big"), ctx.span_id.to_bytes(8, "big"), int(ctx.trace_flags)


def _send(record) -> None:
    import time

    _local.busy = True  # whatever runs below and logs isn't sent again
    try:
        try:
            body = record.getMessage()
        except Exception:  # noqa: BLE001
            body = str(record.msg)
        attrs = {
            "code.file.path": record.pathname,
            "code.line.number": record.lineno,
            "code.function.name": record.funcName,
            "thread.id": record.thread,
            "thread.name": record.threadName,
        }
        exc = record.exc_info[1] if record.exc_info else None
        if exc is not None:
            import traceback

            attrs["exception.type"] = type(exc).__qualname__ if type(exc).__module__ in (
                "builtins", "__main__") else f"{type(exc).__module__}.{type(exc).__qualname__}"
            attrs["exception.message"] = str(exc)
            attrs["exception.stacktrace"] = "".join(traceback.format_exception(*record.exc_info))
        if record.stack_info:
            attrs["code.stacktrace"] = record.stack_info
        for key, value in record.__dict__.items():
            if key not in _STANDARD and key not in attrs and isinstance(
                    value, (str, int, float, bool)):
                attrs[key] = value
        trace_id, span_id, flags = _ids()
        _nsolid.log(record.name, int(record.created * 1e9), time.time_ns(),
                    severity(record.levelno), record.levelname, body, attrs, trace_id, span_id,
                    flags)
    finally:
        _local.busy = False
