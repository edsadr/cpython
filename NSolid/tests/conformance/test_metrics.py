"""Mirrors N|Solid's test/agents/test-grpc-metrics.mjs and
test-grpc-metrics-interval-reconfigure.mjs."""

import pathlib
import re
import time

ALLOCATE = """
import sys, gc
gc.collect()
for _ in range(200):
    junk = [[i] * 10 for i in range(2000)]
    cycle = []; cycle.append(cycle)
sys.stdin.readline()
"""


def metrics_of(event):
    rm = event.message.resource_metrics[0]
    attrs = {kv.key: kv.value for kv in rm.resource.attributes}
    names = {m.name: m for sm in rm.scope_metrics for m in sm.metrics}
    return attrs, names, rm


def test_otlp_metrics_every_interval(console, agent):
    a = agent(code=ALLOCATE)
    s = a.session()
    first = console.wait_event("OtlpMetrics", lambda e: e.agent_id == s.agent_id)
    attrs, names, rm = metrics_of(first)
    assert attrs["service.name"].string_value == "conformance"
    assert attrs["service.instance.id"].string_value == s.agent_id
    assert attrs["process.runtime.name"].string_value == "cpython"
    assert attrs["process.pid"].int_value == a.pid
    assert rm.scope_metrics[0].scope.name == "nsolid"
    # N|Solid's names for what the Console already charts.
    for name in ("cpuPercent", "cpuUserPercent", "cpuSystemPercent", "rss", "uptime",
                 "freeMem", "totalMem", "load1m", "ctxSwitchVoluntaryCount", "pageFaultSoftCount",
                 "gcCount", "gcFullCount", "gcDurUs"):
        assert name in names, name
    # OpenTelemetry's names for what only Python has.
    for name in ("cpython.gc.collections", "cpython.gc.collected_objects",
                 "cpython.gc.uncollectable_objects", "process.thread.count",
                 "process.cpu.time", "process.memory.virtual"):
        assert name in names, name
    assert names["rss"].gauge.data_points[0].as_int > 1_000_000
    gens = {p.attributes[0].value.int_value: p.as_int
            for p in names["cpython.gc.collections"].sum.data_points}
    assert set(gens) == {0, 1, 2} and gens[2] >= 1  # gc.collect() runs the oldest
    assert names["process.thread.count"].gauge.data_points[0].as_int >= 3  # main, T1, T2
    gc_point = names["gcCount"].sum.data_points[0]
    assert {kv.key: kv.value for kv in gc_point.attributes}["thread.id"].int_value == 0
    time.sleep(0.5)
    assert console.count("OtlpMetrics") >= 2


def test_gc_pauses_are_timed(console, agent):
    a = agent(code=ALLOCATE)
    s = a.session()
    event = console.wait_event(
        "OtlpMetrics",
        lambda e: e.agent_id == s.agent_id
        and metrics_of(e)[1]["gcDurUs"].summary.data_points[0].count > 0,
    )
    point = metrics_of(event)[1]["gcDurUs"].summary.data_points[0]
    quantiles = {q.quantile: q.value for q in point.quantile_values}
    assert set(quantiles) == {0.5, 0.99}
    assert 0 < quantiles[0.5] <= quantiles[0.99]


def test_metrics_command_replies_with_the_latest_sample(console, agent):
    a = agent()
    s = a.session()
    reply = console.reply(s, "metrics", "ExportMetrics")
    assert len(reply.message.body.resource_metrics) == 1
    assert reply.message.common.command == "metrics"


def test_interval_reconfigure(console, agent):
    a = agent(NSOLID_INTERVAL="5000")
    s = a.session()
    console.reply(s, "reconfigure", "ExportReconfigure", reconfigure={"interval": 100})
    start = console.count("OtlpMetrics")
    time.sleep(1.2)
    assert console.count("OtlpMetrics") - start >= 5


def test_pause_metrics(console, agent):
    a = agent()
    s = a.session()
    console.wait_event("OtlpMetrics")
    console.reply(s, "reconfigure", "ExportReconfigure", reconfigure={"pauseMetrics": True})
    time.sleep(0.3)
    paused = console.count("OtlpMetrics")
    time.sleep(0.8)
    assert console.count("OtlpMetrics") == paused



GIL = {"cpython.gil.acquisitions", "cpython.gil.contended_acquisitions",
       "cpython.gil.forced_switches", "cpython.gil.hold_time", "cpython.gil.wait_time"}

METRICS_H = pathlib.Path(__file__).resolve().parents[2] / "src/_nsolid/core/metrics.h"


def declared_metrics():
    """metrics.h's list, as the N|Solid Console's generator reads it:
    name -> (kind, unit, value type, description)."""
    text = METRICS_H.read_text()
    lines = text[text.index("#define NSOLID_PYTHON_METRICS(V)"):].splitlines()
    body = []
    for line in lines:
        body.append(line.rstrip().removesuffix("\\"))
        if not line.rstrip().endswith("\\"):
            break
    literal = r'"((?:[^"\\]|\\.)*)"'
    entry = re.compile(r'V\(\s*\w+\s*,\s*' + literal + r'\s*,\s*(\w+)\s*,\s*' + literal
                       + r'\s*,\s*(\w+)\s*,\s*((?:"(?:[^"\\]|\\.)*"\s*)+)\)')
    out = {}
    for name, kind, unit, value, description in entry.findall(" ".join(body[1:])):
        text = "".join(re.findall(literal, description))
        assert "\\" not in text, name
        out[name] = (kind, unit, value, text)
    return out


def check_declared(names):
    """The metrics.h metrics among names are sent as it declares them."""
    for name, (kind, unit, value, description) in declared_metrics().items():
        if name not in names:
            continue
        metric = names[name]
        assert metric.WhichOneof("data") == {"kCounter": "sum", "kGauge": "gauge"}[kind], name
        assert (metric.unit, metric.description) == (unit, description), name
        point = getattr(metric, metric.WhichOneof("data")).data_points[0]
        assert point.WhichOneof("value") == {"kInt": "as_int", "kDouble": "as_double"}[value], name


def test_metrics_h_lists_the_gil_metrics():
    assert set(declared_metrics()) == GIL | {"cpython.gil.enabled"}


def test_gil_only_on_nodesource_build(console, agent, runtime):
    a = agent(code="""
        import sys, threading, _nsolid
        def spin():
            n = 0
            for _ in range(2_000_000): n += 1
        threads = [threading.Thread(target=spin) for _ in range(2)]
        for t in threads: t.start()
        for t in threads: t.join()
        print(_nsolid.hooks()["present"], flush=True)
        sys.stdin.readline()
    """)
    hooks = a.proc.stdout.readline().strip() == "True"
    s = a.session()
    done = time.monotonic()  # the threads have taken the GIL by now
    event = console.wait_event("OtlpMetrics", lambda e: e.agent_id == s.agent_id and e.at > done)
    _, names, _ = metrics_of(event)
    check_declared(names)
    # Whether the GIL is on, only where it can be off.
    assert ("cpython.gil.enabled" in names) == runtime["free_threaded"]
    if runtime["free_threaded"]:
        assert names["cpython.gil.enabled"].gauge.data_points[0].as_int == 0
    # Upstream CPython has no GIL statistics to read, and with the GIL off
    # N|Solid's free-threaded build has nothing to count.
    if not hooks or runtime["free_threaded"]:
        assert not GIL & set(names)
        return
    assert GIL <= set(names)
    acquisitions = names["cpython.gil.acquisitions"].sum
    assert acquisitions.is_monotonic
    assert acquisitions.data_points[0].as_int > 0
    assert names["cpython.gil.hold_time"].sum.data_points[0].as_double > 0
