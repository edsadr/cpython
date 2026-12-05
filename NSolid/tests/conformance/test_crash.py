"""Fatal signals as exit events with the Python frames that crashed. Mirrors
the abort cases of N|Solid's agent tests; N|Solid reports a native crash
from the process itself, and so does the Python agent, from its signal
handler, or from the next start when the dying process couldn't."""

import os
import signal
import sys
import time

import pytest

pytestmark = pytest.mark.skipif(not sys.platform.startswith("linux"), reason="Linux only")

SEGV = """
import sys

def charge(card):
    import ctypes
    return ctypes.string_at(0)  # reads address 0

def checkout():
    return charge("4242")

sys.stdin.readline()
checkout()
"""


def exit_of(console, a):
    s = a.session()
    console.reply(s, "info", "ExportInfo")  # connected
    return s


def spool(tmp_path):
    return tmp_path / f"nsolid-{os.getuid()}"


def test_segfault(console, agent, tmp_path):
    a = agent(SEGV, TMPDIR=str(tmp_path))
    s = exit_of(console, a)
    code, _, err = a.finish(stdin="\n")
    assert code == -signal.SIGSEGV, err
    body = console.wait_event("ExportExit", lambda e: e.agent_id == s.agent_id).message.body
    assert body.code == signal.SIGSEGV and body.signal == "SIGSEGV"
    assert body.error.message.startswith("Segmentation fault (SIGSEGV) at 0x0 in thread ")
    stack = body.error.stack
    assert stack.startswith("Traceback (most recent call last):\n")
    lines = stack.splitlines()
    at = [i for i, line in enumerate(lines) if line.startswith('  File "<string>"')]
    assert [lines[i] for i in at] == [
        '  File "<string>", line 12, in <module>',
        '  File "<string>", line 9, in checkout',
        '  File "<string>", line 6, in charge',
    ]
    assert lines[-1] == "SIGSEGV: Segmentation fault at 0x0"
    # Sent, so not kept for the next start.
    assert list(spool(tmp_path).iterdir()) == []


def test_abort(console, agent, tmp_path):
    a = agent("import os, sys; sys.stdin.readline(); os.abort()", TMPDIR=str(tmp_path))
    s = exit_of(console, a)
    code, _, _ = a.finish(stdin="\n")
    assert code == -signal.SIGABRT
    body = console.wait_event("ExportExit", lambda e: e.agent_id == s.agent_id).message.body
    assert body.code == signal.SIGABRT and body.signal == "SIGABRT"
    assert body.error.message.startswith("Aborted (SIGABRT) in thread ")
    assert " at 0x" not in body.error.message
    assert 'File "<string>", line 1, in <module>' in body.error.stack


def test_a_crash_in_another_thread(console, agent, tmp_path, runtime):
    code = """
    import ctypes, sys, threading
    def work():
        ctypes.string_at(0)
    sys.stdin.readline()
    t = threading.Thread(target=work, name="crasher")
    t.start(); t.join()
    """
    a = agent(code, TMPDIR=str(tmp_path))
    s = exit_of(console, a)
    rc, _, _ = a.finish(stdin="\n")
    assert rc == -signal.SIGSEGV
    body = console.wait_event("ExportExit", lambda e: e.agent_id == s.agent_id).message.body
    # Python names its threads for the system from 3.14 on.
    named = tuple(runtime["version"][:2]) >= (3, 14)
    assert body.error.message.endswith("(crasher)" if named else ")")
    assert 'File "<string>", line 4, in work' in body.error.stack
    assert "in <module>" not in body.error.stack  # the main thread's frames aren't its


@pytest.mark.parametrize("before", [True, False], ids=["before the agent", "after the agent"])
def test_faulthandler_still_reports(console, agent, tmp_path, before):
    # -X faulthandler installs its handler first; faulthandler.enable() in
    # the application, after the agent's.
    args = ["-X", "faulthandler"] if before else []
    code = SEGV.replace("import sys", "import faulthandler, sys; faulthandler.enable()", 1)
    a = agent(SEGV if before else code, args=args, TMPDIR=str(tmp_path))
    s = exit_of(console, a)
    rc, _, err = a.finish(stdin="\n")
    assert rc == -signal.SIGSEGV
    assert "Fatal Python error: Segmentation fault" in err
    assert 'File "<string>", line 6 in charge' in err
    body = console.wait_event("ExportExit", lambda e: e.agent_id == s.agent_id).message.body
    assert body.signal == "SIGSEGV"
    assert 'File "<string>", line 6, in charge' in body.error.stack


SMALL_STACK = """
import ctypes, mmap, sys

# The alternate signal stack faulthandler gives a thread with musl: SIGSTKSZ
# (8 KiB there) and the kernel's minimum for a signal frame, with nothing
# mapped below it, so a handler that needs more faults instead of quietly
# writing over whatever is there.
class Stack(ctypes.Structure):
    _fields_ = [("sp", ctypes.c_void_p), ("flags", ctypes.c_int), ("size", ctypes.c_size_t)]

libc = ctypes.CDLL(None, use_errno=True)
libc.getauxval.restype = ctypes.c_ulong
page = mmap.PAGESIZE
size = 8192 + (libc.getauxval(51) or 2048)  # AT_MINSIGSTKSZ, or MINSIGSTKSZ
size = (size + page - 1) // page * page
area = mmap.mmap(-1, page + size, prot=mmap.PROT_READ | mmap.PROT_WRITE)
base = ctypes.addressof(ctypes.c_char.from_buffer(area))
assert libc.mprotect(ctypes.c_void_p(base), ctypes.c_size_t(page), 0) == 0
assert libc.sigaltstack(ctypes.byref(Stack(base + page, 0, size)), None) == 0

def charge(card):
    return ctypes.string_at(0)

sys.stdin.readline()
charge("4242")
"""


def test_a_crash_on_a_small_signal_stack(console, agent, tmp_path):
    # The handler runs on the thread's alternate stack, whoever set it up:
    # faulthandler's, with musl, is this small.
    a = agent(SMALL_STACK, TMPDIR=str(tmp_path))
    s = exit_of(console, a)
    rc, _, err = a.finish(stdin="\n")
    assert rc == -signal.SIGSEGV, err
    body = console.wait_event("ExportExit", lambda e: e.agent_id == s.agent_id).message.body
    assert body.signal == "SIGSEGV"
    assert 'line 22, in charge' in body.error.stack


def test_unsent_crash_goes_up_at_the_next_start(console, agent, tmp_path):
    # Nothing listens: the record stays in the spool.
    a = agent(SEGV, TMPDIR=str(tmp_path), NSOLID_GRPC="127.0.0.1:9")
    rc, _, err = a.finish(stdin="\n")
    assert rc == -signal.SIGSEGV, err
    [name] = [p.name for p in spool(tmp_path).iterdir()]
    assert name == f"crash-{name[6:46]}-{a.pid}.txt"
    crashed = name[6:46]
    assert (spool(tmp_path).stat().st_mode & 0o777) == 0o700

    before = time.time()
    b = agent(TMPDIR=str(tmp_path))
    s = b.session()
    assert s.agent_id != crashed
    ev = console.wait_event("ExportExit", lambda e: e.agent_id == crashed)
    assert ev.message.body.signal == "SIGSEGV"
    assert 'File "<string>", line 6, in charge' in ev.message.body.error.stack
    # When it crashed, not when it was sent.
    assert 0 < ev.message.common.recorded.seconds <= before
    b.finish(stdin="\n")
    assert list(spool(tmp_path).iterdir()) == []
    # The new agent's own exit is its own.
    console.wait_event("ExportExit", lambda e: e.agent_id == s.agent_id)


def test_a_refused_crash_is_kept(agent, tmp_path):
    from mock_console import MockConsole
    import grpc

    refusing = MockConsole(refuse=grpc.StatusCode.UNAVAILABLE)
    try:
        a = agent(SEGV, TMPDIR=str(tmp_path), using=refusing)
        rc, _, _ = a.finish(stdin="\n")
        assert rc == -signal.SIGSEGV
        assert len(list(spool(tmp_path).iterdir())) == 1
    finally:
        refusing.stop()


def test_no_record_after_stop(console, agent, tmp_path):
    code = """
    import ctypes, nsolid, sys
    sys.stdin.readline()
    nsolid.stop()
    ctypes.string_at(0)
    """
    a = agent(code, TMPDIR=str(tmp_path))
    a.session()
    rc, _, _ = a.finish(stdin="\n")
    assert rc == -signal.SIGSEGV
    assert console.count("ExportExit") == 0
    assert list(spool(tmp_path).iterdir()) == []


def test_a_spool_open_to_others_is_refused(console, agent, tmp_path):
    d = spool(tmp_path)
    d.mkdir(mode=0o777)
    d.chmod(0o777)
    a = agent(SEGV, TMPDIR=str(tmp_path), NSOLID_GRPC="127.0.0.1:9")
    rc, _, err = a.finish(stdin="\n")
    assert rc == -signal.SIGSEGV
    assert "not keeping crash records" in err
    assert list(d.iterdir()) == []


def test_a_record_from_an_earlier_process_with_the_same_pid(console, agent, tmp_path):
    # A container's pid 1 restarting: the record's pid is this process's.
    code = f"""
    import os, nsolid
    d = os.path.join({str(tmp_path)!r}, f"nsolid-{{os.getuid()}}")
    os.makedirs(d, mode=0o700)
    def write(agent, text):
        with open(os.path.join(d, f"crash-{{agent}}-{{os.getpid()}}.txt"), "w") as f:
            f.write(text)
    write("a" * 40, "nsolid-crash 1\\nagent " + "a" * 40 + "\\npid 1\\nsignal 7 SIGBUS\\n"
          "time 1733400000123\\nmessage Bus error (SIGBUS) at 0x10 in thread 1\\nstack\\n"
          "No Python frames in thread 1 ().\\nSIGBUS: Bus error at 0x10\\n")
    write("b" * 40, "nsolid-crash 1\\nagent " + "b" * 40 + "\\npid 1\\nsignal 11")  # cut short
    nsolid.start(grpc={console.address!r}, grpcInsecure=True)
    import sys, time; sys.stdin.readline()
    deadline = time.monotonic() + 5  # the Console's reply may still be on its way
    while os.listdir(d) and time.monotonic() < deadline:
        time.sleep(0.05)
    print(sorted(os.listdir(d)))
    """
    a = agent(code, TMPDIR=str(tmp_path), NSOLID_GRPC=None, NSOLID_GRPC_INSECURE=None)
    ev = console.wait_event("ExportExit", lambda e: e.agent_id == "a" * 40)
    body = ev.message.body
    assert (body.code, body.signal) == (7, "SIGBUS")
    assert body.error.message == "Bus error (SIGBUS) at 0x10 in thread 1"
    assert body.error.stack.endswith("SIGBUS: Bus error at 0x10\n")
    assert (ev.message.common.recorded.seconds, ev.message.common.recorded.nanoseconds) == (
        1733400000, 123000000)
    rc, out, err = a.finish(stdin="\n")
    assert rc == 0, err
    assert out.strip() == "[]"  # sent, and the unreadable one dropped
    assert console.count("ExportExit") == 2  # that one, and this process's own
