"""Mirrors N|Solid's test-grpc-profile.mjs, test-grpc-heap-profile.mjs,
test-grpc-heap-sampling.mjs and test-grpc-snapshot.mjs, for what the Python
agent doesn't do yet: each replies with one Asset carrying a 404."""

import pytest


@pytest.mark.parametrize("command", ["profile", "heap_profile", "heap_sampling", "snapshot"])
def test_replies_not_available(console, agent, command):
    a = agent()
    rid = console.command(a.session(), command, profile={"thread_id": 0, "duration": 100})
    ev = console.wait_event("ExportAsset", lambda e: e.message[0].common.requestId == rid)
    assert len(ev.message) == 1
    assert ev.message[0].common.error.code == 404
    assert ev.message[0].complete
