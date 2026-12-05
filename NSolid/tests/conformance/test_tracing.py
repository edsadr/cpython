"""The application's OpenTelemetry spans as OTLP spans, with tracingEnabled.
N|Solid traces Node.js's own modules; the Python agent takes the spans the
application's OpenTelemetry instrumentation makes, with or without the SDK."""

import json
import subprocess

import pytest
from conftest import PYTHON, WAIT


def _importable(module: str) -> bool:
    import os

    env = dict(os.environ)
    if extra := os.environ.get("NSOLID_TEST_PYTHONPATH"):
        env["PYTHONPATH"] = extra
    return subprocess.run([PYTHON, "-c", f"import {module}"], env=env,
                          capture_output=True).returncode == 0


pytestmark = pytest.mark.skipif(not _importable("opentelemetry.sdk.trace"),
                                reason="needs opentelemetry-sdk")

ON = {"NSOLID_TRACING_ENABLED": "1"}


def spans(console):
    """Every span the Console has: (scope name, scope version, span, resource attrs)."""
    out = []
    for e in list(console.events):
        if e.method != "OtlpTraces":
            continue
        for rs in e.message.resource_spans:
            res = {kv.key: kv.value for kv in rs.resource.attributes}
            for ss in rs.scope_spans:
                for sp in ss.spans:
                    out.append((ss.scope.name, ss.scope.version, sp, res))
    return out


def attrs(kvs):
    def plain(v):
        kind = v.WhichOneof("value")
        return getattr(v, kind) if kind else None
    return {kv.key: plain(kv.value) for kv in kvs}


def wait_spans(console, names, timeout=10):
    names = set(names)
    console.wait_event("OtlpTraces", lambda e: names <= {s.name for _, _, s, _ in spans(console)},
                       timeout)
    return {s.name: (scope, version, s, res) for scope, version, s, res in spans(console)
            if s.name in names}


SDK_APP = """
import json, sys
from opentelemetry import trace
from opentelemetry.sdk.trace import TracerProvider
from opentelemetry.sdk.trace.export import SimpleSpanProcessor
from opentelemetry.sdk.trace.export.in_memory_span_exporter import InMemorySpanExporter

exporter = InMemorySpanExporter()
provider = TracerProvider()
provider.add_span_processor(SimpleSpanProcessor(exporter))
trace.set_tracer_provider(provider)
tracer = trace.get_tracer("checkout", "2.1.0")

with tracer.start_as_current_span("POST /orders", kind=trace.SpanKind.SERVER,
                                  attributes={"http.request.method": "POST"}) as root:
    root.add_event("validated", {"items": 3})
    try:
        with tracer.start_as_current_span("charge card", kind=trace.SpanKind.CLIENT):
            raise RuntimeError("card declined")
    except RuntimeError:
        pass
print(json.dumps(sorted(s.name for s in exporter.get_finished_spans())))
sys.stdin.readline()
"""


def test_sdk_spans_reach_the_console(console, agent):
    a = agent(SDK_APP, **ON)
    s = a.session()
    got = wait_spans(console, ["POST /orders", "charge card"])
    scope, version, root, res = got["POST /orders"]
    _, _, child, _ = got["charge card"]
    assert (scope, version) == ("checkout", "2.1.0")
    assert res["service.instance.id"].string_value == s.agent_id
    assert root.kind == 2 and child.kind == 3  # SERVER, CLIENT
    assert len(root.trace_id) == 16 and child.trace_id == root.trace_id
    assert child.parent_span_id == root.span_id and not root.parent_span_id
    assert root.flags & 0x1 and root.flags & 0x100  # sampled; parent's remoteness known
    assert attrs(root.attributes) == {"http.request.method": "POST"}
    assert [(e.name, attrs(e.attributes)) for e in root.events] == [("validated", {"items": 3})]
    assert child.status.code == 2 and "card declined" in child.status.message
    exc = [e for e in child.events if e.name == "exception"][0]
    assert attrs(exc.attributes)["exception.type"] == "RuntimeError"
    assert root.end_time_unix_nano >= child.end_time_unix_nano > child.start_time_unix_nano
    # The application's own exporter got them too.
    rc, out, err = a.finish(stdin="\n")
    assert rc == 0, err
    assert json.loads(out) == ["POST /orders", "charge card"]


def test_nothing_without_tracing_enabled(console, agent):
    a = agent(SDK_APP)
    a.session()
    rc, out, err = a.finish(stdin="\n")
    assert rc == 0, err
    assert json.loads(out) == ["POST /orders", "charge card"]
    assert console.count("OtlpTraces") == 0


API_APP = """
import json, sys
from opentelemetry import trace
# A library takes its tracer before anyone configures OpenTelemetry.
tracer = trace.get_tracer("orders-lib", "0.9")

with tracer.start_as_current_span("load order", attributes={"order.id": 7}) as outer:
    with tracer.start_as_current_span("query db", kind=trace.SpanKind.CLIENT) as inner:
        inner.set_attribute("db.system.name", "postgresql")
    try:
        with tracer.start_as_current_span("render"):
            raise ValueError("bad template")
    except ValueError:
        pass
    print(json.dumps([outer.is_recording(), format(outer.get_span_context().trace_id, "032x")]))
sys.stdout.flush()
sys.stdin.readline()
"""


def test_api_only_spans_are_recorded_by_the_agent(console, agent):
    a = agent(API_APP, **ON)
    a.session()
    got = wait_spans(console, ["load order", "query db", "render"])
    scope, version, outer, _ = got["load order"]
    _, _, inner, _ = got["query db"]
    _, _, render, _ = got["render"]
    assert (scope, version) == ("orders-lib", "0.9")
    assert inner.parent_span_id == outer.span_id == render.parent_span_id
    assert inner.trace_id == outer.trace_id
    assert attrs(outer.attributes) == {"order.id": 7}
    assert attrs(inner.attributes) == {"db.system.name": "postgresql"} and inner.kind == 3
    assert render.status.code == 2 and "bad template" in render.status.message
    assert [e.name for e in render.events] == ["exception"]
    rc, out, err = a.finish(stdin="\n")
    assert rc == 0, err
    recording, trace_id = json.loads(out)
    assert recording is True and trace_id == outer.trace_id.hex()


def test_api_only_spans_are_no_ops_without_tracing_enabled(console, agent):
    a = agent(API_APP)
    a.session()
    rc, out, err = a.finish(stdin="\n")
    assert rc == 0, err
    assert json.loads(out)[0] is False
    assert console.count("OtlpTraces") == 0


def test_the_application_provider_takes_over(console, agent):
    code = """
    from opentelemetry import trace
    tracer = trace.get_tracer("early-lib")
    with tracer.start_as_current_span("before the provider"):
        pass
    from opentelemetry.sdk.trace import TracerProvider
    trace.set_tracer_provider(TracerProvider())
    with tracer.start_as_current_span("after the provider") as span:
        print(type(span).__module__)
    """ + WAIT
    a = agent(code, **ON)
    got = wait_spans(console, ["before the provider", "after the provider"])
    assert got["after the provider"][0] == "early-lib"
    rc, out, err = a.finish(stdin="\n")
    assert rc == 0, err
    assert out.strip() == "opentelemetry.sdk.trace"  # the SDK's span, not the agent's
    assert "Overriding of current TracerProvider" not in err
    names = [s.name for _, _, s, _ in spans(console)]
    assert names.count("after the provider") == 1


def test_trace_sample_rate_keeps_traces_whole(console, agent):
    code = """
    import sys
    from opentelemetry import trace
    tracer = trace.get_tracer("sampler")
    for i in range(60):
        with tracer.start_as_current_span(f"root {i}"):
            with tracer.start_as_current_span(f"child {i}"):
                pass
    print("done")
    sys.stdout.flush()
    """ + WAIT
    a = agent(code, NSOLID_TRACE_SAMPLE_RATE="0.5", **ON)
    a.session()
    assert a.proc.stdout.readline().strip() == "done"
    import time

    time.sleep(1)
    by_trace: dict[bytes, int] = {}
    for _, _, s, _ in spans(console):
        by_trace[s.trace_id] = by_trace.get(s.trace_id, 0) + 1
    assert set(by_trace.values()) <= {2}
    assert 10 <= len(by_trace) <= 50


def test_log_records_carry_the_active_span(console, agent):
    code = """
    import logging
    from opentelemetry import trace
    tracer = trace.get_tracer("traced")
    with tracer.start_as_current_span("handle request"):
        logging.getLogger("app").warning("inside a span")
    """ + WAIT
    agent(code, **ON)
    got = wait_spans(console, ["handle request"])
    span = got["handle request"][2]
    console.wait_event("OtlpLogs")
    records = [r for e in console.events if e.method == "OtlpLogs"
               for rl in e.message.resource_logs for sl in rl.scope_logs for r in sl.log_records]
    record = next(r for r in records if r.body.string_value == "inside a span")
    assert record.trace_id == span.trace_id and record.span_id == span.span_id
    assert record.flags == 1


def test_tracing_enabled_by_reconfigure(console, agent):
    code = """
    import sys
    from opentelemetry import trace
    tracer = trace.get_tracer("late")
    for line in sys.stdin:
        with tracer.start_as_current_span(line.strip()):
            pass
        print("ok", flush=True)
    """
    a = agent(code)
    s = a.session()
    a.proc.stdin.write("while off\n")
    a.proc.stdin.flush()
    assert a.proc.stdout.readline().strip() == "ok"
    console.reply(s, "reconfigure", "ExportReconfigure", reconfigure={"tracingEnabled": True})
    a.proc.stdin.write("once on\n")
    a.proc.stdin.flush()
    assert a.proc.stdout.readline().strip() == "ok"
    wait_spans(console, ["once on"])
    assert "while off" not in [sp.name for _, _, sp, _ in spans(console)]
