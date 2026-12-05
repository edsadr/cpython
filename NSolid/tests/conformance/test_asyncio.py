"""asyncio applications: records from tasks, asyncio's own error reports,
and coroutines in CPU profiles."""

import json

APP = """
import asyncio, gc, logging, sys

log = logging.getLogger("orders")

async def handle(n):
    await asyncio.sleep(0.01 * n)
    log.warning("order %d handled", n)

async def fail():
    raise ValueError("lost in a task")

async def crunch():
    total = 0
    loop = asyncio.get_running_loop()
    end = loop.time() + 1.5
    while loop.time() < end:
        total += sum(range(1000))
        if total % 7 == 0:
            await asyncio.sleep(0)
    return total

async def main():
    await asyncio.gather(*(handle(n) for n in range(3)))
    asyncio.get_running_loop().create_task(fail())
    await asyncio.sleep(0.05)
    gc.collect()  # the failed task, never awaited, is collected and reported
    print("ready", flush=True)
    await asyncio.get_running_loop().run_in_executor(None, sys.stdin.readline)
    await crunch()

asyncio.run(main())
sys.stdin.readline()
"""


def records(console):
    return [(sl.scope.name, r) for e in list(console.events) if e.method == "OtlpLogs"
            for rl in e.message.resource_logs for sl in rl.scope_logs for r in sl.log_records]


def attrs(r):
    def plain(v):
        kind = v.WhichOneof("value")
        return getattr(v, kind) if kind else None
    return {kv.key: plain(kv.value) for kv in r.attributes}


def test_asyncio(console, agent):
    a = agent(APP)
    s = a.session()
    console.reply(s, "info", "ExportInfo")
    assert a.proc.stdout.readline().strip() == "ready"

    want = {f"order {n} handled" for n in range(3)}
    console.wait_event("OtlpLogs", lambda e: want <= {r.body.string_value
                                                      for _, r in records(console)})
    handled = [r for _, r in records(console) if r.body.string_value in want]
    assert {attrs(r)["code.function.name"] for r in handled} == {"handle"}

    def lost(r):
        return attrs(r).get("exception.message") == "lost in a task"
    console.wait_event("OtlpLogs", lambda e: any(lost(r) for _, r in records(console)))
    scope, r = next((sc, r) for sc, r in records(console) if lost(r))
    assert scope == "asyncio" and r.severity_number == 17
    assert "never retrieved" in r.body.string_value
    assert attrs(r)["exception.type"] == "ValueError"

    rid = console.command(s, "profile", profile={"duration": 1000})
    a.proc.stdin.write("\n")
    a.proc.stdin.flush()
    ev = console.wait_event("ExportAsset", lambda e: e.message[0].common.requestId == rid, 15)
    profile = json.loads(b"".join(m.data for m in ev.message))
    names = {n["callFrame"]["functionName"] for n in profile["nodes"]}
    assert "crunch" in names, sorted(names)
    rc, _, err = a.finish(stdin="\n")
    assert rc == 0, err
