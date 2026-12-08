"""Continuous CPU profiles (contCpuProfile): OTLP Profiles, as N|Solid's
eBPF profiler sends them, of the Python threads that were on a CPU. Each
thread is a resource with thread.id (0 for the main thread), each second of
it a profile, each sample one observation with its time."""

import sys
import textwrap
import time

import pytest

APP = textwrap.dedent("""\
    import gc, sys, threading, time

    def busy_main(until):
        x = 0
        while time.monotonic() < until:
            x += 1
        return x

    def spin(stop):
        n = 0
        while not stop.is_set():
            n += 1

    def idle_wait(ev):
        ev.wait()

    class Cycle:
        def __init__(self):
            self.me = self

    def collect(until):
        while time.monotonic() < until:
            for _ in range(20000):
                Cycle()
            gc.collect()

    stop = threading.Event()
    spinner = threading.Thread(target=spin, args=(stop,), name="spinner")
    waiter = threading.Thread(target=idle_wait, args=(stop,), name="waiter")
    if "threads" in sys.argv:
        spinner.start()
        waiter.start()
    print(spinner.native_id, waiter.native_id, flush=True)
    while True:
        line = sys.stdin.readline().split()
        if not line or line[0] == "exit":
            break
        work, seconds = line
        if work == "busy":
            busy_main(time.monotonic() + float(seconds))
        elif work == "gc":
            collect(time.monotonic() + float(seconds))
        else:
            time.sleep(float(seconds))
        print("done", flush=True)
    stop.set()
""")

PERIOD_NS = 1_000_000_000 // 19

linux_only = pytest.mark.skipif(
    not sys.platform.startswith("linux"),
    reason="off Linux every thread counts as running: the profile is of wall time")


def launch(agent, tmp_path, *words, **env):
    script = tmp_path / "continuous_app.py"
    script.write_text(APP)
    a = agent(code=f"import sys, runpy; sys.argv = [{str(script)!r}, *{list(words)!r}]; "
              f"runpy.run_path({str(script)!r}, run_name='__main__')", **env)
    spinner, waiter = (int(x) if x != "None" else 0 for x in a.proc.stdout.readline().split())
    return a, script, spinner, waiter


def work(a, what, seconds):
    a.proc.stdin.write(f"{what} {seconds}\n")
    a.proc.stdin.flush()
    assert a.proc.stdout.readline().strip() == "done"


def exports(console, agent_id):
    return [e for e in list(console.events) if e.method == "OtlpProfiles"
            and e.agent_id == agent_id]


def samples(request):
    """(thread.id, profile, sample's frames leaf first as (name, file, line),
    timestamp) for every sample of an export."""
    d = request.dictionary
    s = d.string_table
    out = []
    for rp in request.resource_profiles:
        attrs = {kv.key: kv.value.string_value for kv in rp.resource.attributes}
        for sp in rp.scope_profiles:
            for p in sp.profiles:
                for smp in p.samples:
                    frames = []
                    for li in d.stack_table[smp.stack_index].location_indices:
                        line = d.location_table[li].lines[0]
                        fn = d.function_table[line.function_index]
                        frames.append((s[fn.name_strindex], s[fn.filename_strindex], line.line))
                    assert list(smp.values) == [1]
                    assert len(smp.timestamps_unix_nano) == 1
                    out.append((attrs["thread.id"], p, frames, smp.timestamps_unix_nano[0]))
    return out


def all_samples(console, agent_id):
    return [x for e in exports(console, agent_id) for x in samples(e.message)]


def line_of(text):
    return APP.splitlines().index(text) + 1


@linux_only
def test_threads_on_a_cpu_are_profiled(console, agent, runtime, tmp_path):
    a, script, spinner, waiter = launch(agent, tmp_path, "threads", NSOLID_CONT_CPU_PROFILE="1",
                                        NSOLID_CONT_CPU_PROFILE_INTERVAL="1000")
    s = a.session()
    work(a, "busy", 2.5)
    console.wait_event("OtlpProfiles", lambda e: e.agent_id == s.agent_id and any(
        f[0][0] == "busy_main" for f in [x[2] for x in samples(e.message)] if f), timeout=5)
    time.sleep(1.5)
    found = exports(console, s.agent_id)
    req = found[0].message
    rp = req.resource_profiles[0]
    attrs = {kv.key: kv.value for kv in rp.resource.attributes}
    assert attrs["service.instance.id"].string_value == s.agent_id
    assert attrs["process.runtime.name"].string_value == "cpython"
    assert rp.scope_profiles[0].scope.name == "nsolid"
    st = req.dictionary.string_table
    p = rp.scope_profiles[0].profiles[0]
    assert (st[p.sample_type.type_strindex], st[p.sample_type.unit_strindex]) == ("samples", "count")
    assert (st[p.period_type.type_strindex], st[p.period_type.unit_strindex]) == ("cpu",
                                                                                "nanoseconds")
    assert p.period == PERIOD_NS
    assert len(p.profile_id) == 16

    every = all_samples(console, s.agent_id)
    for _, prof, _, ts in every:
        assert prof.time_unix_nano % 1_000_000_000 == 0
        assert prof.duration_nano == 1_000_000_000
        assert prof.time_unix_nano <= ts < prof.time_unix_nano + prof.duration_nano
    by_thread = {}
    for thread, _, frames, _ in every:
        by_thread.setdefault(thread, []).append(frames)
    main = [f for f in by_thread.get("0", []) if f]
    assert any(f[0][:2] == ("busy_main", str(script)) for f in main), main[:3]
    lines = {line_of("    while time.monotonic() < until:"), line_of("        x += 1")}
    assert any(f[0][2] in lines for f in main if f[0][0] == "busy_main")
    # Leaf first, down to the code -c ran. (A sample taken while the
    # interpreter still imports site at startup ends at _find_and_load, which
    # C calls: under ThreadSanitizer the first second can hold one.)
    assert all(f[-1][0] == "<module>" for f in main if f[0][0] == "busy_main")
    spun = by_thread.get(str(spinner), [])
    assert sum(1 for f in spun if f and f[0][0] == "spin") >= 5, len(spun)
    # Waiting isn't CPU time.
    assert len(by_thread.get(str(waiter), [])) <= 2
    # The two busy threads take turns with the GIL: together about one CPU,
    # 19 samples a second. Without a GIL, each has a CPU of its own.
    cpus = 2 if runtime["free_threaded"] else 1
    assert 20 <= len(main) + len(spun) <= 19 * 6 * cpus


def test_off_unless_asked(console, agent, tmp_path):
    a, *_ = launch(agent, tmp_path)
    s = a.session()
    work(a, "busy", 1.5)
    time.sleep(0.5)
    assert not exports(console, s.agent_id)
    assert console.reply(s, "reconfigure", "ExportReconfigure").message.body.contCpuProfile is False


@linux_only
def test_reconfigured_on_and_off(console, agent, tmp_path):
    a, *_ = launch(agent, tmp_path, NSOLID_CONT_CPU_PROFILE_INTERVAL="1000")
    s = a.session()
    body = console.reply(s, "reconfigure", "ExportReconfigure",
                         reconfigure={"contCpuProfile": True}).message.body
    assert body.contCpuProfile is True
    time.sleep(0.3)  # T1 applies it at its next turn
    work(a, "busy", 1.5)
    console.wait_event("OtlpProfiles", lambda e: e.agent_id == s.agent_id, timeout=5)
    console.reply(s, "reconfigure", "ExportReconfigure", reconfigure={"contCpuProfile": False})
    # The windows gathered since the last export still go.
    time.sleep(0.5)
    before = len(exports(console, s.agent_id))
    work(a, "busy", 1.5)
    time.sleep(0.5)
    assert len(exports(console, s.agent_id)) == before


def test_a_profile_is_refused_while_it_runs(console, agent, tmp_path):
    a, *_ = launch(agent, tmp_path, NSOLID_CONT_CPU_PROFILE="1")
    s = a.session()
    rid = console.command(s, "profile", profile={"duration": 100})
    messages = console.wait_event("ExportAsset", lambda e: e.message[0].common.requestId == rid,
                                  5).message
    assert len(messages) == 1
    assert messages[0].common.error.code == 409
    assert "contCpuProfile" in messages[0].common.error.message


@linux_only
def test_the_last_windows_go_at_exit(console, agent, tmp_path):
    a, *_ = launch(agent, tmp_path, NSOLID_CONT_CPU_PROFILE="1")  # an export every 30 s
    s = a.session()
    work(a, "busy", 1.5)
    a.proc.stdin.write("exit\n")
    a.proc.stdin.flush()
    a.proc.wait(timeout=10)
    console.wait_event("ExportExit", lambda e: e.agent_id == s.agent_id, timeout=5)
    every = all_samples(console, s.agent_id)
    assert sum(1 for t, _, f, _ in every if t == "0" and f and f[0][0] == "busy_main") >= 10


@linux_only
def test_the_garbage_collector(console, agent, tmp_path):
    a, *_ = launch(agent, tmp_path, NSOLID_CONT_CPU_PROFILE="1",
                   NSOLID_CONT_CPU_PROFILE_INTERVAL="1000")
    s = a.session()
    work(a, "gc", 2.5)
    time.sleep(1.5)
    gc = [f for t, _, f, _ in all_samples(console, s.agent_id)
          if t == "0" and f and f[0][0] == "(garbage collector)"]
    assert gc
    # Collections start where objects are made, or in gc.collect().
    assert all(f[1][0] in ("collect", "Cycle.__init__") for f in gc), gc[:3]
    assert all(f[0][1:] == ("", 0) for f in gc)
