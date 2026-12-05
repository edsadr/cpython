"""Mirrors N|Solid's test/agents/test-grpc-startup-times.mjs."""


def test_startup_times(console, agent):
    # Once __main__ runs: on NodeSource's build the agent starts before site,
    # and a phase the interpreter hasn't reached has no time yet.
    a = agent(code="import sys; print('main', flush=True); sys.stdin.readline()")
    assert a.proc.stdout.readline().strip() == "main"
    reply = console.reply(a.session(), "startup_times", "ExportStartupTimes")
    times = dict(reply.message.body)
    # Nanoseconds after the process started.
    assert 0 < times["agent_started"] < 30_000_000_000
    hooks = {"runtime_initialized", "core_initialized", "interpreter_initialized"}
    if hooks & set(times):  # the NodeSource build
        assert times["runtime_initialized"] <= times["core_initialized"]
        assert times["core_initialized"] <= times["interpreter_initialized"]
        assert times["interpreter_initialized"] <= times["main_started"]
