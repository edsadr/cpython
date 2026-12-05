"""Mirrors N|Solid's test/agents/test-grpc-reconfigure.mjs."""


def test_reconfigure_reports_the_whole_config(console, agent):
    a = agent(NSOLID_TAGS="a")
    s = a.session()
    empty = console.reply(s, "reconfigure", "ExportReconfigure").message.body
    assert list(empty.tags) == ["a"]
    assert empty.interval == 200
    assert empty.contCpuProfile is False
    assert not empty.HasField("ebpfProfiling")

    changed = console.reply(
        s, "reconfigure", "ExportReconfigure",
        reconfigure={"tags": ["x", "y"], "blockedLoopThreshold": 500, "tracingEnabled": True,
                     "traceSampleRate": 0.25},
    ).message.body
    assert list(changed.tags) == ["x", "y"]
    assert changed.blockedLoopThreshold == 500
    assert changed.tracingEnabled is True
    assert changed.traceSampleRate == 0.25
    assert changed.interval == 200  # unchanged

    # An empty tags list leaves the tags alone; info reports the new ones.
    again = console.reply(s, "reconfigure", "ExportReconfigure",
                          reconfigure={"tags": []}).message.body
    assert list(again.tags) == ["x", "y"]
    assert list(console.reply(s, "info", "ExportInfo").message.body.tags) == ["x", "y"]


def test_continuous_profiling_is_reported_off(console, agent):
    a = agent()
    s = a.session()
    body = console.reply(s, "reconfigure", "ExportReconfigure",
                         reconfigure={"contCpuProfile": True}).message.body
    assert body.contCpuProfile is False


def test_update_config_from_code(console, agent):
    a = agent(code="""
        import sys, nsolid
        nsolid.update_config(tags=["from-code"], interval=1000)
        print(nsolid.config()["tags"], nsolid.config()["interval"], flush=True)
        sys.stdin.readline()
    """)
    s = a.session()
    line = a.proc.stdout.readline().strip()
    assert line == "['from-code'] 1000"
    assert list(console.reply(s, "info", "ExportInfo").message.body.tags) == ["from-code"]
