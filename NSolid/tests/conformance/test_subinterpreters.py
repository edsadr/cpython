"""Subinterpreters. The agent is the process's and lives in the main
interpreter: _nsolid refuses to load anywhere else, and code running in a
subinterpreter doesn't get in its way."""

import json

SUB = '''
import logging, sys, threading
logging.getLogger("sub").warning("from a subinterpreter")
t = threading.Thread(target=lambda: None)
t.start(); t.join()
try:
    import _nsolid
    print("loaded", flush=True)
except ImportError as e:
    print("refused:", e, flush=True)
total = 0
for i in range(3_000_000):  # busy while the main interpreter is profiled
    total += i
'''

APP = """
import json, logging, sys, threading

def run(code):
    try:
        from concurrent import interpreters  # 3.14 and later
        interp = interpreters.create()
        try:
            interp.exec(code)
        finally:
            interp.close()
        return
    except ImportError:
        pass
    try:
        import _interpreters as low  # 3.13
    except ImportError:
        import _xxsubinterpreters as low  # 3.12
    interp = low.create()
    try:
        failed = low.exec(interp, code) if hasattr(low, "exec") else low.run_string(interp, code)
        if failed:
            raise RuntimeError(failed)
    finally:
        low.destroy(interp)

sys.stdin.readline()
t = threading.Thread(target=run, args=(SUB,), name="sub")
t.start()
while t.is_alive():
    sum(range(10_000))  # the main interpreter's own work
t.join()
logging.getLogger("main").warning("after the subinterpreter")
sys.stdin.readline()
"""


def test_subinterpreters(console, agent):
    a = agent(f"SUB = {SUB!r}\n" + APP)
    s = a.session()
    console.reply(s, "info", "ExportInfo")
    rid = console.command(s, "profile", profile={"duration": 1000})
    a.proc.stdin.write("\n")
    a.proc.stdin.flush()
    line = a.proc.stdout.readline()
    assert line.startswith("refused:") and "_nsolid" in line, line

    ev = console.wait_event("ExportAsset", lambda e: e.message[0].common.requestId == rid, 15)
    assert ev.message[-1].complete
    assert not any(m.common.HasField("error") for m in ev.message)
    profile = json.loads(b"".join(m.data for m in ev.message))
    assert profile["samples"]

    def logged(e, text):
        return any(r.body.string_value == text for rl in e.message.resource_logs
                   for sl in rl.scope_logs for r in sl.log_records)

    console.wait_event("OtlpLogs", lambda e: logged(e, "after the subinterpreter"))
    # The subinterpreter's logging is its own: the agent's hook isn't in it.
    assert not [e for e in console.events if e.method == "OtlpLogs"
                and logged(e, "from a subinterpreter")]
    rc, _, err = a.finish(stdin="\n")
    assert rc == 0, err
    console.wait_event("ExportExit", lambda e: e.agent_id == s.agent_id)
