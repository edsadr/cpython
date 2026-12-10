"""Tests for N|Solid's hooks: Include/internal/pycore_nsolid.h."""

import importlib.util
import json
import os
import subprocess
import sys
import textwrap
import time
import unittest
from test import support
from test.support import import_helper, os_helper

_testinternalcapi = import_helper.import_module('_testinternalcapi')

ENABLING_VARIABLES = (
    'NSOLID_COMMAND', 'NSOLID_GRPC', 'NSOLID_SAAS', 'NSOLID_OTLP',
    'NSOLID_STATSD',
)
MARKS = (
    'runtime_init', 'core_init', 'site_start', 'site_end', 'init_done',
    'main_start',
)
REPORT = textwrap.dedent('''
    import _testinternalcapi
    print(_testinternalcapi.nsolid_is_enabled())
    print(*_testinternalcapi.nsolid_get_marks())
''')
NO_MODULE = (b'N|Solid: -X nsolid or an NSOLID_* environment variable '
             b'enables the agent, but this Python has no _nsolid module')
# Whether Tools/nsolid/build.py built the agent into this interpreter.
HAVE_AGENT = importlib.util.find_spec('_nsolid') is not None


def run(*args, code=REPORT, agent=None, **env_vars):
    """Runs Python without the caller's NSOLID_* variables. With agent,
    PYTHONPATH points to a directory whose _nsolid.py holds agent.

    TMPDIR is a directory removed after the run: the agent keeps its
    crash records in $TMPDIR/nsolid-<uid>, made when it starts."""
    env = {k: v for k, v in os.environ.items()
           if not k.startswith('NSOLID_') and k != 'PYTHONPATH'}
    env.update(env_vars)
    with os_helper.temp_dir() as path:
        env['TMPDIR'] = path
        if agent is not None:
            with open(os.path.join(path, '_nsolid.py'), 'w') as f:
                f.write(textwrap.dedent(agent))
            env['PYTHONPATH'] = path
        return subprocess.run([sys.executable, *args, '-c', code],
                              capture_output=True, env=env)


def report(proc):
    """Whether the agent is enabled, and the marks by name."""
    enabled, marks = proc.stdout.decode().splitlines()[-2:]
    return enabled == 'True', dict(zip(MARKS, map(int, marks.split())))


def run_with_callbacks(code):
    """Runs code with _testinternalcapi's callbacks, which print what
    they're called with."""
    code = ('import _testinternalcapi\n'
            '_testinternalcapi.nsolid_set_test_callbacks()\n'
            + textwrap.dedent(code))
    return run(code=code)


def finalized(proc):
    return [line for line in proc.stdout.decode().splitlines()
            if line.startswith('nsolid finalize:')]


# The agent that starts, and says so.
AGENT = '''
    import sys
    def _start():
        print('agent started, site imported:', 'site' in sys.modules,
              file=sys.stderr)
'''


@support.requires_subprocess()
class EnableTests(unittest.TestCase):

    def check(self, *args, enabled, **env_vars):
        proc = run(*args, agent=AGENT, **env_vars)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(report(proc)[0], enabled)
        self.assertEqual(b'agent started' in proc.stderr, enabled)

    def test_disabled_by_default(self):
        self.check(enabled=False)

    def test_x_option(self):
        self.check('-X', 'nsolid', enabled=True)
        self.check('-X', 'nsolid=1', enabled=True)
        self.check('-X', 'nsolid=0', enabled=False)

    def test_x_option_overrides_environment(self):
        self.check('-X', 'nsolid=0', enabled=False, NSOLID_GRPC='localhost')

    def test_x_option_invalid(self):
        proc = run('-X', 'nsolid=2')
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn(b'-X nsolid=n option: n must be 0 or 1', proc.stderr)

    def test_environment(self):
        for name in ENABLING_VARIABLES:
            with self.subTest(name=name):
                self.check(enabled=True, **{name: 'localhost:9001'})

    def test_environment_empty(self):
        self.check(enabled=False, NSOLID_COMMAND='')

    def test_environment_ignored(self):
        # -E and -I ignore PYTHONPATH too: the agent is missing, so check
        # the flag only.
        for option in ('-E', '-I'):
            with self.subTest(option=option):
                proc = run(option, NSOLID_COMMAND='localhost:9001')
                self.assertEqual(proc.returncode, 0, proc.stderr)
                self.assertFalse(report(proc)[0])
                self.assertEqual(proc.stderr, b'')


@support.requires_subprocess()
class InertTests(unittest.TestCase):

    def test_agent_not_imported(self):
        # Even where an agent could be imported.
        proc = run(agent=AGENT,
                   code='import sys; print("_nsolid" in sys.modules)')
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.strip(), b'False')
        self.assertEqual(proc.stderr, b'')

    @unittest.skipUnless(os.path.isdir('/proc/self/task'), 'Linux /proc')
    def test_no_threads(self):
        # The hooks start no thread of their own: the main thread is alone.
        proc = run(code='import os; print(len(os.listdir("/proc/self/task")))')
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.strip(), b'1')


@support.requires_subprocess()
class StartTests(unittest.TestCase):

    def test_starts_before_site(self):
        proc = run('-X', 'nsolid', agent=AGENT)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn(b'agent started, site imported: False', proc.stderr)

    @unittest.skipIf(HAVE_AGENT, 'this build has the agent')
    def test_missing_module(self):
        proc = run('-X', 'nsolid', code='print("ran")')
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.strip(), b'ran')
        self.assertIn(NO_MODULE, proc.stderr)

    def test_failing_agent(self):
        # The application runs without the agent.
        for agent in ('def _start(): raise RuntimeError("no config")',
                      'raise RuntimeError("no config")',
                      'import _nsolid_missing_dependency',
                      'pass'):
            with self.subTest(agent=agent):
                proc = run('-X', 'nsolid', code='print("ran")', agent=agent)
                self.assertEqual(proc.returncode, 0, proc.stderr)
                self.assertEqual(proc.stdout.strip(), b'ran')
                self.assertIn(b"Exception ignored while starting N|Solid's "
                              b"agent", proc.stderr)
                self.assertNotIn(NO_MODULE, proc.stderr)


class StdlibTests(unittest.TestCase):

    def test_module_names(self):
        # Built or not, as other modules a build can leave out.
        self.assertIn('nsolid', sys.stdlib_module_names)
        self.assertIn('_nsolid', sys.stdlib_module_names)

    @unittest.skipUnless(HAVE_AGENT, 'needs Tools/nsolid/build.py')
    @support.requires_subprocess()
    def test_bundled_agent(self):
        # The agent the interpreter starts is the standard library's.
        proc = run('-X', 'nsolid', code='''if 1:
            import _nsolid, nsolid, os
            print(nsolid.agent_id() is not None)
            stdlib = os.path.dirname(os.__file__)
            print(os.path.dirname(nsolid.__path__[0]) == stdlib)
            print(nsolid.__version__ == _nsolid.__version__)
            print(_nsolid.hooks())
        ''', NSOLID_GRPC='127.0.0.1:9')
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.decode().splitlines(), [
            'True', 'True', 'True',
            "{'present': True, 'enabled': True}",
        ])


@support.requires_subprocess()
class MarkTests(unittest.TestCase):

    def test_marks(self):
        before = time.monotonic_ns()
        proc = run()
        after = time.monotonic_ns()
        self.assertEqual(proc.returncode, 0, proc.stderr)
        marks = list(report(proc)[1].values())
        self.assertEqual(len(marks), len(MARKS))
        self.assertEqual(marks, sorted(marks))
        self.assertGreater(marks[0], before)
        self.assertLess(marks[-1], after)

    def test_marks_without_site(self):
        proc = run('-S')
        self.assertEqual(proc.returncode, 0, proc.stderr)
        marks = report(proc)[1]
        self.assertEqual((marks['site_start'], marks['site_end']), (0, 0))
        self.assertGreater(marks['main_start'], marks['init_done'])
        self.assertGreater(marks['init_done'], marks['runtime_init'])

    def test_marks_set_once(self):
        # Reading the marks again later returns the same values.
        marks = _testinternalcapi.nsolid_get_marks()
        self.assertEqual(_testinternalcapi.nsolid_get_marks(), marks)


@support.requires_subprocess()
class CallbackTests(unittest.TestCase):

    def check_exit_code(self, code, exit_code):
        proc = run_with_callbacks(code)
        self.assertEqual(proc.returncode, exit_code, proc.stderr)
        self.assertEqual(finalized(proc), [
            f'nsolid finalize: has_exit_code=1 exit_code={exit_code}'])

    def test_exit_code(self):
        self.check_exit_code('pass', 0)
        self.check_exit_code('import sys; sys.exit(3)', 3)
        self.check_exit_code('raise ValueError', 1)

    @unittest.skipIf(sys.platform == 'win32', 'POSIX signals')
    def test_keyboard_interrupt(self):
        # Python ends by SIGINT, so the agent reports what a shell shows.
        proc = run_with_callbacks('raise KeyboardInterrupt')
        self.assertEqual(proc.returncode, -2, proc.stderr)
        self.assertEqual(finalized(proc), [
            'nsolid finalize: has_exit_code=1 exit_code=130'])

    def test_after_threads_and_atexit(self):
        proc = run_with_callbacks('''
            import atexit, threading, time
            def work():
                time.sleep(0.2)
                print('thread done', flush=True)
            atexit.register(print, 'atexit ran', flush=True)
            threading.Thread(target=work).start()
        ''')
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.decode().splitlines(), [
            'thread done',
            'atexit ran',
            'nsolid finalize: has_exit_code=1 exit_code=0',
        ])

    def test_once(self):
        # Ending a subinterpreter doesn't finalize the agent.
        import_helper.import_module('_interpreters')
        proc = run_with_callbacks('''
            import _interpreters
            _interpreters.destroy(_interpreters.create())
        ''')
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(len(finalized(proc)), 1)

    def test_os_exit(self):
        proc = run_with_callbacks('import os; os._exit(4)')
        self.assertEqual(proc.returncode, 4, proc.stderr)
        self.assertEqual(finalized(proc), [])

    def test_fatal_error(self):
        import_helper.import_module('_testcapi')
        proc = run_with_callbacks('''
            import _testcapi
            from test.support import SuppressCrashReport
            with SuppressCrashReport():
                _testcapi.fatal_error(b'MESSAGE')
        ''')
        self.assertNotEqual(proc.returncode, 0)
        stderr = proc.stderr.decode()
        # After Python's own report.
        self.assertIn('Fatal Python error: ', stderr)
        self.assertIn('nsolid fatal error: MESSAGE', stderr)
        self.assertLess(stderr.index('Fatal Python error: '),
                        stderr.index('nsolid fatal error: MESSAGE'))
        self.assertEqual(finalized(proc), [])


GIL_WORKLOAD = '''
    import json, sys, threading, time, _testinternalcapi
    if not sys._is_gil_enabled():
        print('{}')
        sys.exit()
    sys.setswitchinterval(1e-4)
    def spin(n):
        while n:
            n -= 1
    def contend():
        threads = [threading.Thread(target=spin, args=(500_000,))
                   for _ in range(3)]
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join()
'''


def gil_stats(test, code):
    """What code prints after GIL_WORKLOAD, as JSON; skips the test where
    the GIL is disabled."""
    proc = run(code=textwrap.dedent(GIL_WORKLOAD) + textwrap.dedent(code))
    test.assertEqual(proc.returncode, 0, proc.stderr)
    result = json.loads(proc.stdout)
    if not result:
        test.skipTest('the GIL is disabled')
    return result


@support.requires_subprocess()
class GilStatsTests(unittest.TestCase):

    def stats(self, code):
        return gil_stats(self, code)

    def test_disabled_by_default(self):
        stats = self.stats('''
            contend()
            print(json.dumps(_testinternalcapi.nsolid_get_gil_stats()))
        ''')
        self.assertEqual(set(stats.values()), {0})

    def test_contended(self):
        stats = self.stats('''
            _testinternalcapi.nsolid_set_gil_stats_enabled(True)
            start = time.monotonic_ns()
            contend()
            elapsed = time.monotonic_ns() - start
            _testinternalcapi.nsolid_set_gil_stats_enabled(False)
            stats = _testinternalcapi.nsolid_get_gil_stats()
            print(json.dumps(dict(stats, elapsed=elapsed)))
        ''')
        self.assertGreater(stats['acquisitions'], stats['contended'])
        self.assertGreater(stats['contended'], 0)
        self.assertGreater(stats['forced'], 0)
        self.assertGreaterEqual(stats['contended'], stats['forced'])
        self.assertGreater(stats['wait_ns'], 0)
        self.assertGreater(stats['hold_ns'], 0)
        # One thread holds the GIL at a time.
        self.assertLessEqual(stats['hold_ns'], stats['elapsed'])

    def test_stop(self):
        stats = self.stats('''
            _testinternalcapi.nsolid_set_gil_stats_enabled(True)
            contend()
            _testinternalcapi.nsolid_set_gil_stats_enabled(False)
            before = _testinternalcapi.nsolid_get_gil_stats()
            contend()
            after = _testinternalcapi.nsolid_get_gil_stats()
            print(json.dumps({'changed': before != after}))
        ''')
        self.assertFalse(stats['changed'])


@support.requires_fork()
@support.requires_subprocess()
class ForkTests(unittest.TestCase):

    def test_exit_codes(self):
        # Each process finalizes the agent once, with its own exit code.
        proc = run_with_callbacks('''
            import os, sys
            pid = os.fork()
            if pid == 0:
                sys.exit(5)
            _, status = os.waitpid(pid, 0)
            code = os.waitstatus_to_exitcode(status)
            print('child exit code', code, flush=True)
            sys.exit(2)
        ''')
        self.assertEqual(proc.returncode, 2, proc.stderr)
        self.assertEqual(proc.stdout.decode().splitlines(), [
            'nsolid finalize: has_exit_code=1 exit_code=5',
            'child exit code 5',
            'nsolid finalize: has_exit_code=1 exit_code=2',
        ])

    def test_marks_inherited(self):
        # The child runs the interpreter its parent started.
        proc = run(code='''if 1:
            import os, _testinternalcapi
            before = _testinternalcapi.nsolid_get_marks()
            pid = os.fork()
            if pid == 0:
                same = _testinternalcapi.nsolid_get_marks() == before
                os.write(1, b'same' if same else b'changed')
                os._exit(0)
            os.waitpid(pid, 0)
        ''')
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout, b'same')

    def test_gil_stats_start_again(self):
        # A new process: the child counts from zero, the parent goes on.
        stats = gil_stats(self, '''
            import os
            _testinternalcapi.nsolid_set_gil_stats_enabled(True)
            contend()
            parent = _testinternalcapi.nsolid_get_gil_stats()
            r, w = os.pipe()
            pid = os.fork()
            if pid == 0:
                child = _testinternalcapi.nsolid_get_gil_stats()
                os.write(w, json.dumps(child).encode())
                os._exit(0)
            os.close(w)
            child = json.loads(os.read(r, 4096))
            os.waitpid(pid, 0)
            after = _testinternalcapi.nsolid_get_gil_stats()
            print(json.dumps(dict(parent=parent, child=child, after=after)))
        ''')
        parent, child, after = stats['parent'], stats['child'], stats['after']
        self.assertGreater(parent['contended'], 0)
        # The child is alone: nothing to wait for. Python's own fork
        # callbacks may take the GIL once or twice before it reads.
        self.assertEqual(
            (child['contended'], child['forced'], child['wait_ns']), (0, 0, 0))
        self.assertLess(child['acquisitions'], 10)
        self.assertLess(child['hold_ns'], parent['hold_ns'])
        self.assertGreaterEqual(after['acquisitions'], parent['acquisitions'])
        self.assertGreaterEqual(after['contended'], parent['contended'])


if __name__ == '__main__':
    unittest.main()
