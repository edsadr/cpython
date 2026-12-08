"""Mirrors N|Solid's test-grpc-snapshot.mjs, "should respect assetsEnabled":
with assetsEnabled off, every command that makes an asset answers with one
Asset carrying a 500, and the request's metadata."""

import pytest
from google.protobuf import struct_pb2

COMMANDS = [
    ("profile", {"duration": 100}),
    ("heap_profile", {"duration": 100}),
    ("heap_sampling", {"duration": 100}),
    ("heap_census", {"heap_census": {}}),
    ("snapshot", {"heap_snapshot": {}}),
]


def ask(console, session, command, args):
    metadata = struct_pb2.Struct()
    metadata.update({"reason": "audit-request"})
    rid = console.command(session, command, profile={"thread_id": 0, "metadata": metadata, **args})
    ev = console.wait_event("ExportAsset", lambda e: e.message[0].common.requestId == rid, 30)
    return ev.message, metadata


@pytest.mark.parametrize("command,args", COMMANDS, ids=[c for c, _ in COMMANDS])
def test_no_assets_while_disabled(console, agent, command, args):
    a = agent()
    s = a.session()
    console.reply(s, "reconfigure", "ExportReconfigure", reconfigure={"assetsEnabled": False})
    messages, metadata = ask(console, s, command, args)
    assert len(messages) == 1
    m = messages[0]
    assert m.complete
    assert m.common.command == command
    assert m.common.error.code == 500
    assert m.common.error.message == "Assets collection disabled(1008)"
    assert m.metadata == metadata

    console.reply(s, "reconfigure", "ExportReconfigure", reconfigure={"assetsEnabled": True})
    messages, _ = ask(console, s, command, args)
    assert messages[-1].complete
    assert not any(m.common.HasField("error") for m in messages)
