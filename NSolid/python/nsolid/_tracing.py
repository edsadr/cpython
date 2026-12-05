"""The application's OpenTelemetry spans, for the Console as OTLP spans.

With tracingEnabled (NSOLID_TRACING_ENABLED), and nothing otherwise:

- With OpenTelemetry's SDK, every TracerProvider gets one more span
  processor, which hands each span the provider records to the agent. The
  application's sampler, processors and exporters work as they did.
- With only OpenTelemetry's API, spans are no-ops until the application
  sets a provider. Until then the agent records them itself: the API's
  ProxyTracer, which libraries hold, falls back to the agent's tracer
  instead of its no-op one. Once the application sets a provider, its
  tracers take over at once: the agent never sets the global provider, so
  never stands in the way of the application's.

traceSampleRate decides by trace id, as OpenTelemetry's TraceIdRatioBased
sampler does, so a trace is sent whole or not at all. Neither the API nor the
SDK is imported for the agent: the hooks wait for the application to import
them.
"""

from __future__ import annotations

import os

import _nsolid

from . import _imports

_installed = False
_ID_LIMIT = (1 << 64) - 1
_NO_PARENT = b""

# OTLP's SpanKind is OpenTelemetry Python's, plus one.
_KIND = {0: 1, 1: 2, 2: 3, 3: 4, 4: 5}


def install() -> None:
    global _installed
    if _installed:
        return
    _installed = True
    _imports.when_imported("opentelemetry.sdk.trace", _hook_sdk)
    _imports.when_imported("opentelemetry.trace", _hook_api)


def sampled(trace_id: int, rate: float) -> bool:
    """TraceIdRatioBased's decision: the trace id's low 64 bits under the rate."""
    if rate <= 0:
        return False
    if rate >= 1:
        return True
    return (trace_id & _ID_LIMIT) < round(rate * (_ID_LIMIT + 1))


def _attributes(attrs) -> dict:
    return dict(attrs) if attrs else {}


def _send(scope, scope_version, context, parent, name, kind, start, end, attributes, events,
          links, status_code, status_message, dropped=(0, 0, 0)) -> None:
    _nsolid.span(
        scope or "", scope_version or "",
        context.trace_id.to_bytes(16, "big"), context.span_id.to_bytes(8, "big"),
        parent.span_id.to_bytes(8, "big") if parent is not None else _NO_PARENT,
        context.trace_state.to_header() if context.trace_state else "",
        # OTLP's flags: the trace flags, then whether the parent is remote.
        int(context.trace_flags) | 0x100 | (0x200 if parent is not None and parent.is_remote
                                            else 0),
        name, _KIND.get(getattr(kind, "value", kind), 0), start or 0, end or 0, attributes,
        [(e[0], e[1], e[2]) for e in events],
        [(c.trace_id.to_bytes(16, "big"), c.span_id.to_bytes(8, "big"),
          c.trace_state.to_header() if c.trace_state else "", int(c.trace_flags), a)
         for c, a in links],
        status_code, status_message or "", *dropped)


# -- OpenTelemetry's SDK -----------------------------------------------------


def _hook_sdk(sdk_trace) -> None:
    processor_base = sdk_trace.SpanProcessor

    class Processor(processor_base):
        """Hands each span the provider records to the agent."""

        def on_end(self, span) -> None:
            try:
                rate = _nsolid.trace_rate()
                ctx = span.context
                if ctx is None or not sampled(ctx.trace_id, rate):
                    return
                scope = span.instrumentation_scope
                status = span.status
                _send(
                    scope.name if scope else "", scope.version if scope else "", ctx, span.parent,
                    span.name, span.kind, span.start_time, span.end_time,
                    _attributes(span.attributes),
                    [(e.name, e.timestamp, _attributes(e.attributes)) for e in span.events],
                    [(link.context, _attributes(link.attributes)) for link in span.links],
                    status.status_code.value, status.description,
                    (span.dropped_attributes, span.dropped_events, span.dropped_links))
            except Exception:  # noqa: BLE001
                _imports.failed("sending an SDK span")

    original_init = sdk_trace.TracerProvider.__init__

    def __init__(self, *args, **kwargs):
        original_init(self, *args, **kwargs)
        try:
            self.add_span_processor(Processor())
        except Exception:  # noqa: BLE001
            _imports.failed("adding the span processor")

    for attr in ("__module__", "__name__", "__qualname__", "__doc__"):
        setattr(__init__, attr, getattr(original_init, attr))
    __init__.__wrapped__ = original_init
    sdk_trace.TracerProvider.__init__ = __init__


# -- OpenTelemetry's API alone ----------------------------------------------


def _hook_api(trace) -> None:
    proxy = getattr(trace, "ProxyTracer", None)
    original = getattr(proxy, "_tracer", None)
    if not isinstance(original, property):
        return  # an API whose proxy works otherwise: no fallback
    tracers: dict[tuple[str, str], object] = {}

    def _tracer(self):
        real = original.fget(self)
        if real is not getattr(self, "_noop_tracer", None) or _nsolid.trace_rate() <= 0:
            return real
        key = (getattr(self, "_instrumenting_module_name", "") or "",
               getattr(self, "_instrumenting_library_version", "") or "")
        tracer = tracers.get(key)
        if tracer is None:
            tracer = tracers.setdefault(key, _make_tracer(trace)(*key))
        return tracer

    proxy._tracer = property(_tracer, doc=original.__doc__)


_tracer_class = None


def _make_tracer(trace):
    """The agent's own Tracer and Span on the API's classes, made once."""
    global _tracer_class
    if _tracer_class is not None:
        return _tracer_class
    import time
    from contextlib import contextmanager

    try:
        from opentelemetry.util._decorator import _agnosticcontextmanager as as_context
    except ImportError:
        as_context = contextmanager
    max_items = 128

    class AgentSpan(trace.Span):
        def __init__(self, name, context, parent, kind, attributes, links, start_time, scope):
            self._name = name
            self._context = context
            self._parent = parent
            self._kind = kind
            self._scope = scope
            self._start = start_time or time.time_ns()
            self._end = None
            self._status = (0, "")
            self._attributes = {}
            self._events = []
            self._links = []
            self._dropped = [0, 0, 0]
            self.set_attributes(attributes or {})
            for link in links or ():
                self.add_link(link.context, getattr(link, "attributes", None))

        def get_span_context(self):
            return self._context

        def set_attributes(self, attributes) -> None:
            for key, value in dict(attributes).items():
                self.set_attribute(key, value)

        def set_attribute(self, key, value) -> None:
            if self._end is not None or not isinstance(key, str) or value is None:
                return
            if key not in self._attributes and len(self._attributes) >= max_items:
                self._dropped[0] += 1
                return
            self._attributes[key] = value

        def add_event(self, name, attributes=None, timestamp=None) -> None:
            if self._end is not None:
                return
            if len(self._events) >= max_items:
                self._dropped[1] += 1
                return
            self._events.append((name, timestamp or time.time_ns(), _attributes(attributes)))

        def add_link(self, context, attributes=None) -> None:
            if self._end is not None or context is None or not context.is_valid:
                return
            if len(self._links) >= max_items:
                self._dropped[2] += 1
                return
            self._links.append((context, _attributes(attributes)))

        def update_name(self, name) -> None:
            if self._end is None:
                self._name = name

        def is_recording(self) -> bool:
            return self._end is None

        def set_status(self, status, description=None) -> None:
            if self._end is not None or self._status[0] == 1:  # OK is final
                return
            if isinstance(status, trace.Status):
                code, description = status.status_code, status.description
            else:
                code = status
            code = int(code.value)
            if code == 0:
                return
            self._status = (code, (description or "") if code == 2 else "")

        def record_exception(self, exception, attributes=None, timestamp=None,
                             escaped=False) -> None:
            import traceback

            attrs = {
                "exception.type": type(exception).__qualname__,
                "exception.message": str(exception),
                "exception.stacktrace": "".join(traceback.format_exception(exception)),
                "exception.escaped": str(escaped),
            }
            attrs.update(_attributes(attributes))
            self.add_event("exception", attrs, timestamp)

        def end(self, end_time=None) -> None:
            if self._end is not None:
                return
            self._end = end_time or time.time_ns()
            try:
                _send(self._scope[0], self._scope[1], self._context, self._parent, self._name,
                      self._kind, self._start, self._end, self._attributes, self._events,
                      self._links, self._status[0], self._status[1], tuple(self._dropped))
            except Exception:  # noqa: BLE001
                _imports.failed("sending a span")

    class AgentTracer(trace.Tracer):
        def __init__(self, name, version):
            self._scope = (name, version)

        def start_span(self, name, context=None, kind=trace.SpanKind.INTERNAL, attributes=None,
                       links=None, start_time=None, record_exception=True,
                       set_status_on_exception=True):
            parent = trace.get_current_span(context).get_span_context()
            span_id = _random_id(64)
            if parent is not None and parent.is_valid:
                trace_id = parent.trace_id
                keep = parent.trace_flags.sampled
                state = parent.trace_state
            else:
                parent = None
                trace_id = _random_id(128)
                keep = sampled(trace_id, _nsolid.trace_rate())
                state = None
            flags = trace.TraceFlags(trace.TraceFlags.SAMPLED if keep else 0)
            ctx = trace.SpanContext(trace_id, span_id, is_remote=False, trace_flags=flags,
                                    trace_state=state)
            if keep:
                try:
                    return AgentSpan(name, ctx, parent, kind, attributes, links, start_time,
                                     self._scope)
                except Exception:  # noqa: BLE001
                    # The application's span still works; it just isn't recorded.
                    _imports.failed("recording a span")
            return trace.NonRecordingSpan(ctx)

        @as_context
        def start_as_current_span(self, name, context=None, kind=trace.SpanKind.INTERNAL,
                                  attributes=None, links=None, start_time=None,
                                  record_exception=True, set_status_on_exception=True,
                                  end_on_exit=True):
            span = self.start_span(name, context, kind, attributes, links, start_time,
                                   record_exception, set_status_on_exception)
            with trace.use_span(span, end_on_exit=end_on_exit, record_exception=record_exception,
                                set_status_on_exception=set_status_on_exception) as current:
                yield current

    _tracer_class = AgentTracer
    return AgentTracer


def _random_id(bits: int) -> int:
    while True:
        n = int.from_bytes(os.urandom(bits // 8), "big")
        if n:
            return n
