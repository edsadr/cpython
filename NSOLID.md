# NodeSource CPython

This is CPython 3.15 with a small set of changes by NodeSource for N|Solid:
hooks that let the N|Solid agent observe the interpreter from start-up to
exit. Without `-X nsolid` or an `NSOLID_*` environment variable, the hooks do
nothing, and the interpreter behaves as upstream's.

As the Python Software Foundation License asks of a work based on Python,
this file summarizes the changes made to it.

## Branches

- `nsolid/3.15`: upstream's `v3.15.x` tag with NodeSource's changes on top.
  It starts at `v3.15.2`. At each new 3.15 release, the changes are rebased
  onto the new tag.
- `python/*`: work stacked on `nsolid/3.15`, one branch per layer, merged by
  pull request.

Upstream's `main` and `3.*` branches, and their workflows, are left as they
are.

## Changes from upstream

- `.github/workflows/nsolid.yml`: CI for the branches above. It builds a debug
  interpreter on Linux x86_64 and aarch64, with glibc and with musl, and runs
  the tests the hooks touch, then, with glibc, builds the agent into it and
  runs the agent's conformance suite on it, installed. It checks that the
  public ABI still matches `Doc/data/python3.15.abi` and that generated files
  are up to date.
- `.github/workflows/nsolid-release.yml`: a release candidate with the agent
  built in, for Linux x86_64 with glibc, kept as the run's artifact
  (`Tools/nsolid/README.md`, "Releases").
- `.github/workflows/nsolid-wheels.yml`: the agent's wheels for upstream
  CPython 3.12 to 3.15, their tests, the agent's cost measured with
  pyperformance, and an image for the N|Solid Console's end-to-end suite
  (`NSolid/README.md`, "Building from source").
- `NSOLID.md`: this file.
- `Include/internal/pycore_nsolid.h` and `Python/nsolid_hooks.c`: the hooks.
  The interpreter records when each start-up phase began and the exit code,
  and calls the agent at finalization and on a fatal error. `-X nsolid`
  (`-X nsolid=0` disables it) or one of `NSOLID_COMMAND`, `NSOLID_GRPC`,
  `NSOLID_SAAS`, `NSOLID_OTLP` and `NSOLID_STATSD` enables the agent; `-E`
  and `-I` ignore the variables. No `PyConfig` field and no public type
  change: the agent calls four exported `_PyNSolid_*` functions.
- `Python/pylifecycle.c` and `Modules/main.c`: the calls to the hooks. They
  record when the runtime, the core (builtins and `sys`), `site` and the
  main interpreter finished initializing, and when `__main__` started. When
  the agent is enabled, the main interpreter imports `_nsolid` and calls
  `_nsolid._start()` before it imports `site`. If the agent can't start,
  Python says why on stderr and runs the application without it.
  `Py_RunMain()` and `Py_Exit()` record the exit code before finalizing;
  for an unhandled `KeyboardInterrupt`, which ends Python by SIGINT, it is
  130, as a shell shows it.
  The agent's finalize callback runs once, when the main interpreter
  finalizes: after the non-daemon threads ended and the atexit callbacks
  ran, before the other threads are stopped. Its fatal-error callback runs
  after Python's own fatal error report.
- `Python/ceval_gil.c`: GIL statistics, off until the agent turns them on:
  how often threads took the main interpreter's GIL, how often they waited
  for it or had to ask the holder to drop it, and how long they waited for
  it and held it. Off, they cost one relaxed atomic load each time a thread
  takes or drops the GIL. The counters live in `Python/nsolid_hooks.c`, so
  no interpreter or thread state structure changes.
- `Modules/posixmodule.c`: in a child after `fork()`, the GIL statistics
  start again from zero, as the agent starts again there as a new process.
- `Modules/_testinternalcapi.c` and `Lib/test/test_nsolid.py`: the tests.
- `Makefile.pre.in`, `PCbuild/pythoncore.vcxproj` and its `.filters`: build
  the hooks.
- `Tools/c-analyzer/cpython/ignored.tsv`: the hooks' globals, which are
  process-wide and read and written atomically.
- `NSolid/`: N|Solid's agent for Python, the `_nsolid` extension and the
  `nsolid` package. It builds on its own into a wheel for upstream CPython
  3.12 and later, and the agent finds the hooks above at run time when it
  runs on this build. Unlike the rest of the fork, it is under the MIT
  license (`NSolid/LICENSE`). `NSolid/README.md` describes it.
- `Lib/nsolid`: a link to `NSolid/python/nsolid`, the agent's package, so
  that it is in the standard library. `nsolid` and `nsolid/_run` are in
  `LIBSUBDIRS` (`Makefile.pre.in`), so `make install` installs it.
- `Tools/nsolid/`: `build.py` builds the agent and has `make` link it into
  the interpreter as the shared module `_nsolid`, through
  `Modules/Setup.local`. Without it, the build has the package but not the
  module, and says so when the agent is enabled.
  `Tools/nsolid/README.md` describes it.
- `Tools/build/generate_stdlib_module_names.py` and
  `Python/stdlib_module_names.h`: `nsolid` and `_nsolid` are in
  `sys.stdlib_module_names`, whether a build has the module or not.

## Building and testing

The interpreter, as upstream's:

```sh
./configure --with-pydebug
make -j"$(nproc)"
make test TESTOPTS="test_embed test_capi test_sys"
```

`NSOLID_TESTS` in `.github/workflows/nsolid.yml` lists the tests CI runs.

With N|Solid's agent built in (`Tools/nsolid/README.md`), here against the
system's gRPC and protobuf:

```sh
./python Tools/nsolid/build.py --system-deps
make -j"$(nproc)"
```

The agent, against the system's gRPC and protobuf for development (the
wheels build their own, at N|Solid's versions):

```sh
cd NSolid
pip install -C cmake.define.NSOLID_DEPS=system ".[test]"
pytest
```

And on this build, which has no grpcio for the mock Console: with the agent
built in, run the tests from another Python (3.12 or later, with the test
extras) and let them start this one, which starts the agent itself:

```sh
NSOLID_TEST_PYTHON=$PWD/python python3 -m pytest NSolid/tests
```
