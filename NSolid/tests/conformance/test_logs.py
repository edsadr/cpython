"""Python's log records as OTLP logs. N|Solid exports the lines written
through nsolid.logger; the Python agent takes them from logging itself."""

import json

from conftest import WAIT


def records(console, agent_id=None):
    """Every log record the Console has, as (scope, record, resource attrs)."""
    out = []
    for e in list(console.events):
        if e.method != "OtlpLogs" or (agent_id and e.agent_id != agent_id):
            continue
        for rl in e.message.resource_logs:
            res = {kv.key: kv.value for kv in rl.resource.attributes}
            for sl in rl.scope_logs:
                for r in sl.log_records:
                    out.append((sl.scope.name, r, res))
    return out


def attrs(record):
    def plain(v):
        kind = v.WhichOneof("value")
        return getattr(v, kind) if kind else None
    return {kv.key: plain(kv.value) for kv in record.attributes}


def wait_record(console, predicate, timeout=10):
    console.wait_event("OtlpLogs", lambda e: any(
        predicate(r) for _, r, _ in records(console, e.agent_id)), timeout)
    return next((s, r, res) for s, r, res in records(console) if predicate(r))


def body(record):
    return record.body.string_value


LOGS = """
import logging, sys
log = logging.getLogger("billing.charges")
log.debug("debug line")
log.info("info line")
log.warning("card %s declined", "4242", extra={"order_id": 991, "retry": True})
try:
    1 / 0
except ZeroDivisionError:
    log.exception("charge failed")
sys.stdin.readline()
"""


def test_warnings_and_errors_reach_the_console(console, agent):
    a = agent(LOGS)
    s = a.session()
    scope, warning, res = wait_record(console, lambda r: body(r) == "card 4242 declined")
    assert scope == "billing.charges"
    assert warning.severity_number == 13 and warning.severity_text == "WARNING"
    assert warning.time_unix_nano > 0 and warning.observed_time_unix_nano >= warning.time_unix_nano
    at = attrs(warning)
    assert at["code.function.name"] == "<module>"
    assert at["code.line.number"] == 6
    assert at["thread.name"] == "MainThread" and at["thread.id"] > 0
    assert at["order_id"] == 991 and at["retry"] is True
    assert res["service.instance.id"].string_value == s.agent_id
    assert res["service.name"].string_value == "conformance"
    assert not warning.trace_id

    _, error, _ = wait_record(console, lambda r: body(r) == "charge failed")
    assert error.severity_number == 17 and error.severity_text == "ERROR"
    at = attrs(error)
    assert at["exception.type"] == "ZeroDivisionError"
    assert at["exception.message"] == "division by zero"
    assert "Traceback (most recent call last)" in at["exception.stacktrace"]
    # Below WARNING: not sent by default.
    assert not [r for _, r, _ in records(console) if body(r) in ("debug line", "info line")]
    assert a.session().agent_id == s.agent_id
    assert console.events[-1].metadata["nsolid-agent-id"] == s.agent_id


def test_log_level(console, agent):
    # Only from loggers the application lets INFO through.
    agent("import logging; logging.root.setLevel(logging.DEBUG)\n" + LOGS,
          NSOLID_LOG_LEVEL="info")
    wait_record(console, lambda r: body(r) == "info line")
    wait_record(console, lambda r: body(r) == "charge failed")
    assert not [r for _, r, _ in records(console) if body(r) == "debug line"]


def test_log_level_off(console, agent):
    a = agent(LOGS + "\nimport nsolid\nprint(nsolid.config()['logLevel'])", NSOLID_LOG_LEVEL="off")
    a.session()
    code, out, err = a.finish(stdin="\n")
    assert code == 0, err
    assert out.strip() == "OFF"
    assert not records(console)


def test_the_application_logging_setup_is_untouched(console, agent):
    # The agent adds no handler: basicConfig() after start still configures.
    code = """
    import logging, sys
    logging.basicConfig(level=logging.INFO, format="APP %(levelname)s %(message)s")
    logging.getLogger("x").warning("seen by both")
    print(len(logging.root.handlers), type(logging.root.handlers[0]).__name__)
    """ + WAIT
    a = agent(code)
    wait_record(console, lambda r: body(r) == "seen by both")
    rc, out, err = a.finish(stdin="\n")
    assert rc == 0, err
    assert out.strip() == "1 StreamHandler"
    assert "APP WARNING seen by both" in err


def test_the_application_record_factory_keeps_working(console, agent):
    code = """
    import logging
    old = logging.getLogRecordFactory()
    def factory(*args, **kwargs):
        record = old(*args, **kwargs)
        record.tenant = "acme"
        return record
    logging.setLogRecordFactory(factory)
    assert logging.getLogRecordFactory() is factory
    logging.getLogger("y").error("with a tenant")
    """ + WAIT
    agent(code)
    _, r, _ = wait_record(console, lambda r: body(r) == "with a tenant")
    assert attrs(r)["tenant"] == "acme"
    # Sent once, though the agent's factory wrapped the application's.
    assert len([x for _, x, _ in records(console) if body(x) == "with a tenant"]) == 1


def test_filtered_records_are_not_sent(console, agent):
    code = """
    import logging
    log = logging.getLogger("f")
    log.addFilter(lambda r: "secret" not in r.getMessage())
    log.warning("the secret is 42")
    log.warning("nothing to hide")
    """ + WAIT
    agent(code)
    wait_record(console, lambda r: body(r) == "nothing to hide")
    assert not [r for _, r, _ in records(console) if "secret" in body(r)]


def test_logging_imported_before_the_agent_starts(console, agent):
    code = f"""
    import logging, nsolid
    nsolid.start(grpc={console.address!r}, grpcInsecure=True)
    logging.getLogger("early").warning("after a late start")
    """ + WAIT
    agent(code, NSOLID_GRPC=None, NSOLID_GRPC_INSECURE=None)
    wait_record(console, lambda r: body(r) == "after a late start")


def test_records_logged_on_the_way_out_are_sent(console, agent):
    code = """
    import logging, sys
    sys.stdin.readline()
    logging.getLogger("z").critical("last words")
    """
    a = agent(code)
    a.session()
    rc, _, err = a.finish(stdin="\n")
    assert rc == 0, err
    _, r, _ = wait_record(console, lambda r: body(r) == "last words", timeout=1)
    assert r.severity_number == 21
    console.wait_event("ExportExit", timeout=5)


def test_log_level_from_update_config(console, agent):
    code = """
    import json, logging, nsolid, sys
    log = logging.getLogger("w")
    nsolid.update_config(logLevel="error")
    log.warning("not this one")
    log.error("this one")
    try:
        nsolid.update_config(logLevel="loud", interval=1000)
    except ValueError as e:
        print(json.dumps([nsolid.config()["logLevel"], nsolid.config()["interval"], str(e)]))
    """ + WAIT
    a = agent(code)
    wait_record(console, lambda r: body(r) == "this one")
    rc, out, err = a.finish(stdin="\n")
    assert rc == 0, err
    level, interval, error = json.loads(out)
    assert level == "ERROR" and interval == 200 and "loud" in error
    assert not [r for _, r, _ in records(console) if body(r) == "not this one"]


def test_status_counts_what_was_sent(console, agent):
    code = """
    import logging, nsolid, sys, time
    for i in range(30):
        logging.getLogger("n").warning("line %d", i)
    deadline = time.monotonic() + 5
    while nsolid.status()["logs_sent"] < 30 and time.monotonic() < deadline:
        time.sleep(0.05)
    print(nsolid.status()["logs_sent"], nsolid.status()["logs_dropped"])
    """
    a = agent(code)
    a.session()
    rc, out, err = a.finish()
    assert rc == 0, err
    assert out.split() == ["30", "0"]


def test_a_thread_exception_is_an_error_record(console, agent):
    code = """
    import threading
    def work():
        raise KeyError("missing")
    t = threading.Thread(target=work, name="worker-1")
    t.start(); t.join()
    """ + WAIT
    a = agent(code)
    scope, r, _ = wait_record(console, lambda r: body(r) == "Exception in thread worker-1")
    assert scope == "threading" and r.severity_number == 17
    at = attrs(r)
    assert at["exception.type"] == "KeyError" and at["exception.message"] == "'missing'"
    assert "in work" in at["exception.stacktrace"]
    assert at["thread.name"] == "worker-1"
    rc, _, err = a.finish(stdin="\n")
    # Python's own report still prints.
    assert rc == 0 and "Exception in thread worker-1" in err and "KeyError" in err


def test_an_unraisable_exception_is_an_error_record(console, agent):
    code = """
    class Leaky:
        def __del__(self):
            raise OSError("close failed")
    Leaky()
    """ + WAIT
    a = agent(code)
    scope, r, _ = wait_record(console, lambda r: "Exception ignored" in body(r))
    assert scope == "sys.unraisablehook" and r.severity_number == 17
    assert "Leaky.__del__" in body(r)
    at = attrs(r)
    assert at["exception.type"] == "OSError" and at["exception.message"] == "close failed"
    rc, _, err = a.finish(stdin="\n")
    assert rc == 0 and "close failed" in err


def test_python_reports_follow_log_level_off(console, agent):
    code = """
    import threading
    threading.Thread(target=lambda: 1 / 0).start()
    """ + WAIT
    a = agent(code, NSOLID_LOG_LEVEL="off")
    a.session()
    rc, _, err = a.finish(stdin="\n")
    assert rc == 0 and "ZeroDivisionError" in err
    assert not records(console)
