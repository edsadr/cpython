"""Mirrors N|Solid's test/agents/test-grpc-command-stream-end.mjs and
test-grpc-command-backoff.mjs."""

import time

import grpc


def test_reconnects_after_the_stream_ends(console, agent):
    a = agent()
    first = a.session()
    console.reply(first, "info", "ExportInfo")
    first.end()
    second = console.wait_session(after=1)
    assert second.agent_id == first.agent_id  # the same process
    assert console.reply(second, "info", "ExportInfo").message.body.pid == a.pid


def test_backs_off(console, agent):
    a = agent()
    s = a.session()
    console.reply(s, "info", "ExportInfo")
    opened = [s.opened_at]
    for i in range(3):
        console.sessions[i].end(grpc.StatusCode.UNAVAILABLE)
        nxt = console.wait_session(after=i + 1, timeout=10)
        # A command proves the stream live; until then the backoff keeps growing.
        opened.append(nxt.opened_at)
    gaps = [b - a for a, b in zip(opened, opened[1:], strict=False)]
    # 500 ms, then 1 s, then 2 s, each less up to half for jitter.
    assert gaps[0] < 1.0
    assert gaps[2] >= 0.9


def test_unknown_commands_are_ignored(console, agent):
    a = agent()
    s = a.session()
    console.command(s, "heap_census_v9")
    time.sleep(0.2)
    assert console.reply(s, "info", "ExportInfo")
