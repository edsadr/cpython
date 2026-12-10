# N|Solid agent for Python

The N|Solid agent for CPython 3.12 and later. It connects a Python process to
the N|Solid Console, as the agent built into N|Solid connects a Node.js
process. The Console then shows the process with its metrics, packages and
events, and can send it commands.

```sh
pip install nsolid
NSOLID_GRPC=console.example.com:443 NSOLID_APPNAME=billing python app.py
```

Installing the package is enough: the agent starts by itself when
`NSOLID_GRPC` or `NSOLID_SAAS` is set, and does nothing otherwise. No code
changes, and no import.

Wheels are built for CPython 3.12 to 3.15, and for the free-threaded
builds of 3.14 and 3.15 (`python3.14t`, `python3.15t`), on Linux
(manylinux_2_28 and musllinux_1_2, x86_64 and aarch64) and, for
development, macOS on Apple silicon, where the Linux-only parts (crash
records, thread states) are off.

This directory is the agent's source. It lives in NodeSource's CPython fork,
whose own changes are listed in `NSOLID.md` at the fork's root. The fork
builds the agent into its interpreter; on upstream CPython, the wheel adds it.
The agent is MIT-licensed (`LICENSE`); the rest of the fork keeps CPython's
license.

## What it sends

- **Info**: the app, its version and tags, the host, the process, and the
  runtime: `cpython`, its version and how it was built (`free-threaded`,
  `jit`, `debug`, and `nodesource` on NodeSource's build).
- **Metrics**, every `interval`: CPU, memory, page faults, context switches
  and load under the names N|Solid's agent uses (`cpuPercent`, `rss`...),
  and Python's own under OpenTelemetry's names: the garbage collector
  (`cpython.gc.*`, plus `gcCount`, `gcFullCount` and the pause summary
  `gcDurUs`), threads and file descriptors. On NodeSource's build, the GIL
  (`cpython.gil.*`): how often threads take it, wait for it, and for how long.
  On a free-threaded build, `cpython.gil.enabled`: 0 while threads run
  without the GIL, 1 once an extension that doesn't declare it can run
  without it has turned it on, for good; the GIL's own metrics come only
  from then on, as there is nothing to count before. The GIL's metrics are
  listed, with their kinds, units and descriptions, in
  `src/_nsolid/core/metrics.h`, which the N|Solid Console generates its
  catalog of them from.
  With asyncio, the main thread's loop under N|Solid's names, as thread 0:
  `loopIdleTime` (nanoseconds waiting for I/O, a running total),
  `loopIterations`, and over the last interval `loopIdlePercent` and
  `loopUtilization` (the share not idle, 0 to 1).
- **Packages**: every installed distribution, with its PyPI name, version,
  requirements and import names, and whether it is loaded.
- **Start-up times**: when the agent started, and on NodeSource's build when
  each of the interpreter's start-up phases ended.
- **Exit**: the exit code (on NodeSource's build; upstream CPython doesn't
  make it readable), or the uncaught exception and its traceback, or the
  signal. A crash (`SIGSEGV`, `SIGBUS`, `SIGFPE`, `SIGILL`, `SIGABRT`) is
  an exit event too, with the address and the crashed thread's Python
  frames as its traceback (Linux).
- **Logs**: Python's `logging` records at `logLevel` (`WARNING` unless set)
  and above, as OTLP log records: the message, the level, the logger's name
  as the instrumentation scope, where it was logged (`code.*`), the thread,
  the exception (`exception.type`, `exception.message`,
  `exception.stacktrace`), the `extra=` fields, and the active OpenTelemetry
  span's ids. The agent adds no handler: a record goes to the Console when a
  logger hands it to its handlers, after the logger's level and filters, so
  `logLevel=INFO` sends INFO records only from loggers the application lets
  INFO through. Exceptions Python reports without a logger are ERROR records
  too: one that ends a thread (`threading.excepthook`, scope `threading`) and
  one Python can't raise, in a `__del__` or a callback
  (`sys.unraisablehook`, scope `sys.unraisablehook`); Python's own report
  still prints. They leave in batches, a fifth of a second after the first;
  4,096 at most wait, and the rest are dropped and counted
  (`nsolid.status()`'s `logs_dropped`).
- **Traces**, with `tracingEnabled`: the spans the application's
  OpenTelemetry instrumentation makes, as OTLP spans, with their
  instrumentation scope, attributes, events, links and status. With
  OpenTelemetry's SDK, every `TracerProvider` gets one more span processor;
  the application's sampler, processors and exporters work as before. With
  only OpenTelemetry's API, spans would be no-ops until the application sets
  a provider: until then, the agent records them itself. It never sets the
  global provider, so once the application sets its own, that one takes
  over. `traceSampleRate` decides by trace id, as OpenTelemetry's
  `TraceIdRatioBased` does, so a trace is sent whole or not at all.
- **GIL holds**: a thread that keeps the GIL while another waits for it,
  past `gilHoldThreshold` (200 ms unless set), is a blocked event with
  reason `BLOCKED_REASON_GIL_HOLD`: the holding thread's native id
  (`gil_holder_thread_id`), how long it has held the GIL, and its Python
  stack, within the threshold and one tick of the first thread asking.
  When it lets go, an unblocked event gives the whole hold. Python code lets
  the GIL go within the switch interval (`sys.getswitchinterval()`, 5 ms)
  of another thread asking, so a long hold is native code that keeps it: a
  C extension, a `ctypes.PyDLL` call, a long regular expression match. A
  thread holding the GIL with none waiting isn't reported. A free-threaded
  build has holds only once its GIL is on.
- **Blocked event loops**: an asyncio callback, a task's step included, that
  runs past `blockedLoopThreshold` (200 ms unless set) is a blocked event
  with reason `BLOCKED_REASON_EVENT_LOOP`, as N|Solid's for a blocked libuv
  loop: how long it has run, how many callbacks the loop has run
  (`callback_cntr`), and the loop thread's Python stack, its top frame the
  code that blocks, within the threshold and one tick. When it ends, an
  unblocked event gives the whole run. The main thread's loop is thread 0;
  a loop on another thread goes by its native id, and `loop_id` tells loops
  apart. Loops that uvloop runs aren't timed (`asyncioTracking` below).
- **Source code** of a module the process loaded, when the Console asks.
- **CPU profiles**, when the Console asks, in V8's `.cpuprofile` format, so
  the Console reads them as Node.js profiles. Each frame is a Python
  function: its qualified name, its file, and its first line (0-based, as
  V8's). `positionTicks` counts the lines that ran. Time outside Python takes
  V8's names: `(idle)` when no thread was on a CPU, `(program)` for a thread
  running with no Python frame, and `(garbage collector)` on top of the
  stack that triggered a collection. A profile is of every Python thread
  when its `thread_id` is 0: the main thread's stacks start at `(root)`, and
  each other thread's under a `(thread: <name>)` node of its own: the name
  `threading` gives it, as the profile ends or, for a thread gone by then,
  as it began; its native id if neither knows it. Any other
  `thread_id` is one thread's native id (`threading.get_native_id()`), and
  a thread that isn't Python's gets a 410. One profile runs at a time
  (another gets a 409); one without a duration runs 10 seconds, and none
  more than an hour. 3.13's experimental free-threaded build takes none
  (404).
- **Continuous CPU profiles**, with `contCpuProfile`, as OTLP Profiles, the
  shape N|Solid's eBPF profiler sends, so the Console stores and shows them
  as it does eBPF profiles. The agent reads the stack of every Python thread
  on a CPU 19 times a second and sends what it gathered every
  `contCpuProfileInterval` (30 seconds unless set), and at exit. Each thread
  is a resource of its own, with `thread.id` (0 for the main thread, as
  N|Solid names it; else its native id); each second of it is a profile
  whose `period` is one sample's CPU time in nanoseconds; each sample is one
  stack, leaf first, with its time. Frames are as in a CPU profile:
  qualified name, file, first line and the line that ran, with
  `(garbage collector)` and `(program)` on top for time outside Python.
  While it runs, a CPU profile the Console asks for gets a 409, as N|Solid
  answers. Off Linux, every thread counts as on a CPU, so the profile is of
  wall time.

- **Heap censuses**, when the Console asks (`heap_census`): live objects
  counted and sized by type, as one `cpython.heapcensus` JSON document (the
  Asset's `format`). The walk starts from the objects the garbage collector
  tracks, the ones `gc.get_objects()` returns, and adds the objects they
  hold that it doesn't: `str`, `bytes`, `int`, `float`, and tuples and dicts
  of those, a dict's `str` keys included. Objects only C code holds are left
  out. A size is `sys.getsizeof()`'s, the object alone, not what it holds;
  a type whose `__sizeof__` is Python code counts its basic size instead,
  as the census runs none of the application's code. Types are named
  `module.qualname` (`str` for builtins), largest total size first, up to
  `max_types` (200 unless set, 10,000 at most) with the rest summed under
  `rest`. A census holds no object's contents, so `redacted` changes
  nothing. It covers the whole process, so `thread_id` must be 0 (else a
  400); one runs at a time (another gets a 409). The application waits
  while it runs, about 0.2 us an object: 0.6 seconds for 2.7 million.

  ```json
  {"format": "cpython.heapcensus", "version": 1, "takenAt": 1765000000000,
   "durationMs": 9.8, "python": "3.12.3", "objects": 35305, "bytes": 3120542,
   "tracked": 10054, "untracked": 25251,
   "types": [{"name": "str", "count": 23142, "size": 1201892},
             {"name": "__main__.Leaky", "count": 5000, "size": 240000}],
   "rest": {"types": 55, "count": 7163, "size": 1678650}}
  ```

- **Heap snapshots**, when the Console asks (`snapshot`): every object the
  census counts and what refers to what, in V8's `.heapsnapshot` layout
  (the Asset's `format` is `v8.heapsnapshot`), which Chrome DevTools and
  the Console read as they read N|Solid's. Each object is a node: a `str`
  is a `string` named by its text (up to 1,024 characters); `int`,
  `float`, `complex` and `bool` are `number`; functions are `closure` and
  code objects `code`, by qualified name; the rest are `object`, named and
  sized as the census names and sizes them. Each reference is an edge,
  named where it has a name: a dict's entries by their `str` keys
  (`property`), small `int` keys (`element`) or `[type]` (`internal`),
  with a `hidden` edge to each key; a list's or tuple's items (`element`);
  an instance's attributes, with or without a `__dict__`, its `__slots__`
  and the fields C types name (`property`); `__class__` (`internal`); a
  weakref's referent (`weak`); and what else the type's traverse function
  shows (`hidden`). The root holds `(modules)`, `sys.modules` by name, and
  `(other roots)`: what nothing reaches from the modules, such as what only
  a running frame's locals hold. Ids number the nodes of one snapshot:
  unlike V8's, they don't follow an object from one snapshot to the next.
  Redacted (`redacted` in the request, or `redactSnapshots`), `str` nodes
  are named `(redacted)`, as are dict entries whose keys aren't interned;
  attribute and other identifier names stay. `disableSnapshots` refuses it
  with a 500, as N|Solid does. `thread_id` must be 0 (else a 400); one
  runs at a time (another gets a 409). The application waits for the walk,
  and with the GIL for most of the rest: about 0.8 us an object in all,
  1.2 seconds, up to 280 MB more memory and a 90 MB snapshot for 1.5
  million objects (Python 3.12, x86-64).

- **Heap profiles**, when the Console asks (`heap_profile`): what the
  application allocated during the window and still holds at its end, by
  the stack that allocated it. `tracemalloc` traces every allocation, 64
  frames deep, from the start of the window (`duration`, 10 seconds unless
  set, an hour at most) to its end, then stops. What is still live becomes
  V8's sampling heap profile (the Asset's `format` is `v8.heapprofile`),
  the call tree N|Solid's heap sampling sends: oldest frame first, each
  node's `selfSize` the live bytes allocated there. Nothing is sampled:
  every live allocation counts. Frames are named as in a CPU profile:
  qualified name, file and first line, from the file's source, since
  `tracemalloc` keeps only files and lines. A def or class line counts for
  the code around it, and a lambda or generator expression only when its
  own statement calls it; one called from elsewhere, such as a lambda kept
  as a callback, is named for the function around it. The agent's own
  allocations are left out. It covers the whole process, so `thread_id`
  must be 0 (else a 400); one runs at a time (another gets a 409), and an
  application that traces with `tracemalloc` itself gets a 409 too, its
  tracing left alone. If the application stops `tracemalloc` during the
  window, the reply is a 500. `track_allocations` changes nothing: every
  allocation is tracked.

  It is costly: during the window, code that does nothing but allocate runs
  up to 40 times slower, 22 frames deep (9 times with 1 frame), and at its
  end the application waits about 0.65 us for each live allocation the
  window made, 2.6 seconds for 4 million. A process that stops or forks
  during the window stops tracing, and sends nothing.

- **Heap sampling**, when the Console asks (`heap_sampling`): the same
  call tree, sampled, for a small part of the cost. A hook on Python's
  three memory allocators (`PyMem_SetAllocator`) samples about one
  allocation every `sample_interval` bytes (512 KiB unless set), as
  N|Solid's does: the gaps between samples are random and exponential, so
  every byte is as likely to be sampled. A sample keeps the stack of the
  thread that allocated it, `stack_depth` frames deep (16 unless set, 128
  at most), until the block is freed. At the end of the window the samples
  still live become the `.heapprofile`, each standing for the bytes its
  sampling missed (V8's estimate, `size / (1 - exp(-size / interval))`).
  Frames are named as in a CPU profile. Allocations with no Python frame
  (a thread outside Python, or a subinterpreter) are under `(program)`.
  `flags` changes nothing. As with heap profiles, `thread_id` must be 0
  (else a 400) and one runs at a time (else a 409). An application tracing
  with `tracemalloc` gets a 409, since `tracemalloc` started first would
  take the hook out when it stops; started during the window, it wraps
  the hook and gives it back, and a heap profile can run then too. If
  something else replaces the allocator during the window, the reply is a
  500. Free-threaded builds sample too. Other threads allocate while the
  hook goes in and out, so it is installed with the context pointer of the
  allocator it wraps: only function pointers change, and no thread can pair
  one allocator's function with another's context.

  At the default interval, code that does nothing but allocate runs 15 to
  25% slower during the window (x86-64, Python 3.12 and 3.14). Each sample
  costs a stack walk, so a small `sample_interval` costs more: at 4 KiB, 15
  to 40% slower. Ending the window takes about 2 us for each sample still
  live, a few milliseconds for each GB left live at the default interval.

## Configuration

The agent reads, in this order (the first wins): the arguments to
`nsolid.start()`, the environment, `pyproject.toml`'s `[tool.nsolid]` table
next to the application, then its `[project]` name and version. Names
follow N|Solid's.

| Variable | `[tool.nsolid]` key | Default | Means |
| --- | --- | --- | --- |
| `NSOLID_GRPC` | `grpc` | | The Console's gRPC endpoint, `host:port`. Turns the agent on. |
| `NSOLID_SAAS` | `saas` | | An ingest token. Turns the agent on, and decides where to connect. |
| `NSOLID_GRPC_INSECURE` | `grpcInsecure` | `false` | Plaintext instead of TLS. |
| `NSOLID_GRPC_CERTS` | `grpcCerts` | system's | A CA bundle (PEM) for the Console's certificate. |
| `NSOLID_GRPC_CLIENT_CERT`, `NSOLID_GRPC_CLIENT_KEY` | `grpcClientCert`, `grpcClientKey` | | A client certificate and its key (PEM files), for mutual TLS. The agent reads them, and the CA bundle, again every minute: a renewed certificate is used from the next connection. Replace the files atomically (write elsewhere, then rename). |
| `NSOLID_GRPC_KEYLOG` | `grpcKeylogFile` | | Set and not `0`: TLS session keys go to `nsolid-tls-keylog-<pid>.log` in the directory the process started in, for Wireshark. For debugging only. |
| `NSOLID_APPNAME` (or `NSOLID_APP`) | `app` | `[project]` name, else the script's or module's name | The application's name. |
| | `appVersion` | `[project]` version | Its version. |
| `NSOLID_TAGS` | `tags` | | Comma-separated tags. |
| `NSOLID_HOSTNAME` | `hostname` | the host's name | The host's name, as the Console shows it. |
| `NSOLID_ENV` | `env` | `prod` | The environment. |
| `NSOLID_INTERVAL` | `interval` | `5000` | Milliseconds between metrics. |
| `NSOLID_TRACING_ENABLED` | `tracingEnabled` | `false` | Send the application's OpenTelemetry spans. |
| `NSOLID_TRACE_SAMPLE_RATE` | `traceSampleRate` | `1` | The share of traces sent, from 0 to 1. |
| `NSOLID_LOG_LEVEL` | `logLevel` | `WARNING` | The lowest level of the log records sent: a `logging` level's name or number, or `off`. |
| `NSOLID_BLOCKED_LOOP_THRESHOLD` | `blockedLoopThreshold` | `200` | Milliseconds an asyncio callback may run before it is reported as a blocked loop. |
| `NSOLID_ASYNCIO_TRACKING` | `asyncioTracking` | `true` | Time asyncio's callbacks and its loop's idle time. The Console's own setting: N\|Solid has none. |
| `NSOLID_GIL_HOLD_THRESHOLD` | `gilHoldThreshold` | `200` | Milliseconds a thread may hold the GIL while another waits for it before the hold is reported. The Console's own setting: N\|Solid has none. |
| `NSOLID_CONT_CPU_PROFILE` | `contCpuProfile` | `false` | Profile the CPU continuously and send the profiles as OTLP. |
| `NSOLID_CONT_CPU_PROFILE_INTERVAL` | `contCpuProfileInterval` | `30000` | Milliseconds between continuous profile exports, at least 1000. |
| `NSOLID_PAUSE_METRICS` | `pauseMetrics` | `false` | Collect metrics without sending them. |
| `NSOLID_SOURCE_CODE_ENABLED` | `sourceCodeEnabled` | `true` | Let the Console read loaded modules' source. |
| `NSOLID_ASSETS_ENABLED` | `assetsEnabled` | `true` | Take CPU profiles, heap profiles, heap sampling, heap censuses and heap snapshots when the Console asks. Off, each answers with a 500, as N\|Solid's agent does. |
| `NSOLID_REDACT_SNAPSHOTS` | `redactSnapshots` | `false` | Redact every heap snapshot, whatever the request asks: `str` contents and dict keys that aren't identifiers. |
| `NSOLID_DISABLE_SNAPSHOTS` | `disableSnapshots` | `false` | Refuse heap snapshots with a 500, as N\|Solid's agent does. The Console can't change it. |
| `NSOLID_DEBUG` | | | The agent's own debug lines, on stderr. |

`python -E` and `python -I` ignore the environment, so the agent doesn't
start from it. The Console can change `interval`, `tags`, `pauseMetrics` and
the rest while the process runs (reconfigure), as it does for N|Solid.

From code:

```python
import nsolid

nsolid.start(grpc="localhost:47051", grpcInsecure=True, app="billing")
nsolid.update_config(tags=["canary"])   # a JSON merge patch; None resets a key
nsolid.status()                         # {"connected": True, ...}
```

## How it works

The agent's core is C++, on gRPC and protobuf at the versions N|Solid uses,
linked into the extension module `_nsolid` with nothing exported but
`PyInit__nsolid`. It runs on two threads of its own, neither of them a
`threading.Thread`:

- **T1**, the I/O thread, holds the connection to the Console: the Command
  stream, every export, the metrics timer. It never attaches a Python thread
  state, so a stuck GIL never stops it. Every quarter of `gilHoldThreshold`
  (5 to 100 ms) it reads the GIL the way the CPU profiler reads stacks
  (below): whether it is held and by which thread, how often it changed
  hands, and whether a waiting thread asked the holder to let go (3.12 keeps
  that request on the interpreter, later versions on the holder's thread
  state). The same holder and count with the request pending is a hold.
  It reads asyncio's loops on the same kind of tick, against
  `blockedLoopThreshold` (below).
- **T2**, the Python worker, attaches to the interpreter only to run what
  needs it (the package inventory, source code, a heap census or snapshot,
  the start and end of a heap profile or of heap sampling), then detaches.

asyncio is timed through `sys.monitoring` (PEP 669), once the application
imports it. The agent takes tool id 3 or 4, whichever is free, and asks for
`PY_START` and `PY_RETURN` on two kinds of functions only: `Handle._run`,
which runs every callback a loop runs, and the selectors' `select()`, where
the loop waits for I/O. An exception leaving a function (`PY_UNWIND`) can
only be asked for every function; the callback returns at once for those
not the agent's. The callbacks are C: they read the clock and write a few
atomic numbers for the loop's thread, in one of 64 slots. A callback inside
a callback counts as the outer one, and a `select()` a callback makes for
itself, or that a thread without a loop makes, isn't idle time. T1 reads
the slots without the GIL. A callback past the threshold is marked as
reported first, then T1 unwinds the loop's thread; the stack goes out only
if the same callback still runs after the walk, so it is the code that
blocks, not what ran next. The callback's end then sends its run time to
T1. Switching `asyncioTracking` off removes the events; their cost is then
nothing. With them on, on Python 3.12, a callback that does nothing takes
about 0.3 µs longer, pyperformance's `async_tree_io` runs up to 6% slower,
its other asyncio benchmarks change no more than their noise, and an
exception costs what it did without the agent.

A CPU profile runs on a third thread, for the length of the profile. It
reads the interpreter's stacks 100 times a second without the GIL, as an
out-of-process profiler would, but from inside the process:

- `py/selfread.c` reads memory through `process_vm_readv()` on the
  process's own pid, or `/proc/self/mem` where a seccomp policy refuses it,
  so a frame freed under the read fails the read instead of crashing the
  process.
- `py/unwind.c` is compiled against the internal headers of the CPython the
  wheel is for, so the layouts of thread states, frames and code objects
  come from the compiler; on 3.13 and later it also checks them against the
  offsets the interpreter publishes for debuggers (`_Py_DebugOffsets`), and
  at start it unwinds its own thread and compares with the interpreter.
  Frames a traceback leaves out (entry frames, frames still setting up)
  stay out. A free-threaded build (3.14 and later) gives each thread its
  own copy of a function's bytecode to specialize: a frame names its
  thread's copy, and its line is read from there.
- A thread counts as running when Linux says it is (`/proc/self/task/<tid>/stat`):
  threads waiting for I/O, a lock or the GIL aren't sampled.
- `core/profile.cc` builds the `.cpuprofile`: one sample per running thread
  per tick, or one `(idle)` sample when none ran.

At the end, T2 asks Python for the names of the threads in the profile, for
a second at most, and T1 streams it to the Console in 64 KiB chunks.

Continuous profiles (`core/continuous.cc`) read stacks the same way, on a
thread of their own, 19 times a second: off the beat of any timer on a
round number of milliseconds. Samples wait in memory until the export,
200,000 at most (past that, new ones are dropped). The profiler keeps its
own copy of each function's name, file and line, and takes a fresh reader
at every export: a reader names functions by the addresses of their code
objects' strings, and a long run frees those and reuses them.

The agent never imports `logging` or OpenTelemetry itself: a finder first on
`sys.meta_path` waits for the application to import them, then wraps
`Logger.callHandlers`, the SDK's `TracerProvider.__init__` and the API's
`ProxyTracer`. A process that uses neither pays nothing for them. With
`NSOLID_DEBUG`, an error in those hooks is printed; it never reaches the
application.

At exit the agent sends the log records and spans still waiting, then the
exit event, and waits up to two seconds for the Console to take it. On
upstream CPython it runs from an `atexit` callback; on NodeSource's build,
from the interpreter's finalize hook, which also gives it the exit code.

A crash can't run Python code, so on Linux the agent has a signal handler
for `SIGSEGV`, `SIGBUS`, `SIGFPE`, `SIGILL` and `SIGABRT`. It allocates
nothing, takes no lock and needs a few KiB of stack, so it runs on any
alternate signal stack, `faulthandler`'s included (about 12 KiB with musl).
It reads the crashed thread's Python frames the way the CPU profiler does,
writes a crash record to
`$TMPDIR/nsolid-<uid>/` (`/tmp` without `TMPDIR`; a directory of the
user's, closed to others, or no records are kept), and wakes a thread of
the agent's, which sends it as the exit event. The handler waits up to
three seconds for the Console to take it, removes the record, and passes
the signal on to the handler that was there before it, such as
`faulthandler`'s, whose report still prints, or to the default action. A
record the Console didn't take, because it was unreachable or the crash
took the agent down with it, stays in that directory, and the next agent to
start with it sends it in the crashed agent's name, with the time of the
crash. After `nsolid.stop()` the handler only passes signals on.

`nsolid.pth` starts the agent on Python 3.12 to 3.14; on 3.15 and later
`nsolid.start` does (PEP 829), and the `.pth` file's import line is ignored.
NodeSource's build starts the agent itself, before `site`, when `_nsolid` is
importable by then: built into the interpreter (the fork's
`Tools/nsolid/README.md`), or on `PYTHONPATH`. Built in, the agent is part
of the standard library, ahead of site-packages: with the wheel installed
too, the built-in agent runs, and `nsolid.__version__` says which version
it is. With the wheel in site-packages only, the build first says it found
no `_nsolid` module; `site` then starts the agent as on upstream CPython.

Forking servers such as gunicorn and uWSGI fork after the agent started. No
thread may run across `fork()`, so just before it the agent stops its two
threads and shuts gRPC down. Just after, the parent's agent reconnects with
the same id, and the child starts its own agent, with a new id: to the
Console, each worker is a process of its own, as each of N|Solid's cluster
workers is. A child that only `exec`s (`subprocess`) runs neither.

gRPC can't shut down while a connection to the Console is still being made,
and a child forked with gRPC still running could hang in it. So before a
fork, the agent lets a connection attempt finish, for up to 2 seconds, then
waits for gRPC to shut down: milliseconds, usually, and 3 seconds at most.
If gRPC is still running after that (a Console, or a proxy in front of it,
that takes the connection and never answers), the agent is off in the
child, and says so on stderr when Python first calls it or at exit.

That takes Python's fork hooks (`os.register_at_fork`), which `os.fork()`
runs: gunicorn's and `multiprocessing`'s workers get them. uWSGI forks in C,
and runs them only with `--py-call-uwsgi-fork-hooks`; it also needs
`--enable-threads`, or the agent's Python thread never gets the GIL:

```sh
uwsgi --master --processes 4 --enable-threads --py-call-uwsgi-fork-hooks ...
```

A child forked without the hooks would inherit a copy of an agent whose
threads aren't there, so the agent is off in it, and says so on stderr when
Python first calls it or at exit. The parent's agent goes on.

### Free-threaded builds

The free-threaded builds of 3.14 and 3.15 run Python threads at once, with
no GIL. The agent does there what it does with one:

- `_nsolid` declares that it runs without the GIL (`Py_mod_gil`), so
  importing it leaves the GIL off.
- Its own locks guard its state, not the GIL: threads that call
  `nsolid.start()` at once start one agent.
- CPU profiles, continuous profiles and crash records read each thread's
  own copy of the bytecode; heap sampling, heap profiles, heap censuses and
  heap snapshots work as with a GIL.
- With the GIL off there are no GIL holds. An extension that doesn't
  declare it can run without the GIL turns it on when it is imported, for
  good, and Python warns (`RuntimeWarning`). `cpython.gil.enabled` then
  goes from 0 to 1. Holds are reported from then on, and on NodeSource's
  build so are the GIL's counters. `PYTHON_GIL=1` turns it on from the
  start.

3.13's free-threaded build was experimental: no wheels are built for it,
and an agent built for it from source takes no CPU profiles.

## Building from source

The agent links gRPC, protobuf and abseil in statically, at N|Solid's
versions (`cmake/deps-source.cmake`), with hidden symbols, so it never
clashes with the grpcio or protobuf wheels in the same process. Where they
come from is `NSOLID_DEPS` (`cmake/deps.cmake`):

- `bundled`, the default: built from source as part of the agent's build,
  only what the agent links. It takes a while the first time.
- `prefix`: built once and installed into a prefix, which every Python
  version's build then uses. The wheels are built this way, once per
  platform:

  ```sh
  tools/build-deps.sh /opt/nsolid-deps
  NSOLID_DEPS=prefix NSOLID_DEPS_PREFIX=/opt/nsolid-deps pip wheel .
  ```

- `system`: the machine's own, for development only:

  ```sh
  sudo apt install libgrpc++-dev protobuf-compiler-grpc cmake
  pip install -C cmake.define.NSOLID_DEPS=system ".[test]"
  pytest
  ```

CMake 3.28 or later builds it. The fork's
`.github/workflows/nsolid-wheels.yml` builds the wheels with cibuildwheel
(`[tool.cibuildwheel]` in `pyproject.toml`), checks each in its own
interpreter (`tests/wheel_check.py`), runs the conformance suite against
them on Python 3.12 to 3.15, 3.14t and 3.15t with gunicorn and uWSGI
(grpcio has no free-threaded wheels, so there pytest and the mock Console
run on 3.12, and the processes under test on the free-threaded Python),
and compares
pyperformance with the agent off and on. It also publishes
`ghcr.io/<owner>/nsolid-python:<branch>`, CPython 3.12 with the agent
(`docker/Dockerfile`), for the N|Solid Console's end-to-end suite. The
macOS wheel builds in a job of its own, which only the publish waits for:
GitHub's macOS arm64 runners are sometimes short. A tag
`nsolid-agent-v<version>` publishes the wheels to TestPyPI, a staging index,
until the fork moves to NodeSource's organization. It uses trusted
publishing: TestPyPI's `nsolid` project trusts the workflow in the
`staging-index` environment, and no token is stored. A tag's wheels never
use the cached dependencies.

`proto/` is the N|Solid Console's protocol, copied unchanged
(`proto/README.md`).

## Tests

`tests/mock_console` is a mock Console: a gRPC server built from `proto/`
that records what the agent sends and sends it commands.
`tests/conformance` starts Python processes with the agent against it, one
behavior per test, each naming the N|Solid agent test it mirrors.
`test_stacks.py` has no counterpart: it checks the stacks the CPU profiler
reads against the interpreter's own `sys._current_frames()`, and their
lines under eight threads of load. `test_free_threaded.py` has none either:
what a free-threaded build changes.

The processes run pytest's own Python, with the installed wheel. To test a
build tree instead, set `NSOLID_TEST_PYTHONPATH` to the build directory and
`python/`; to test another interpreter, such as NodeSource's build, which has
no grpcio, set `NSOLID_TEST_PYTHON` to it (`NSOLID.md` at the fork's root).
The fork's `nsolid.yml` does that on every push: the suite on NodeSource's
debug build, beside the tests of the build's own changes.

`tools/suite-against.sh PYTHON BUILD_DIR` does it for any interpreter: it
builds the agent against it with the system's gRPC, then runs the suite in
it. The fork's `nsolid-nightly.yml` runs it every night against CPython's
main branch, against the latest release of each Python the agent supports,
and on two sanitizer builds of the fork's CPython, with the agent built
with the same sanitizer (`-DNSOLID_SANITIZER=thread` or `address`):
free-threaded with ThreadSanitizer, and with AddressSanitizer. A sanitizer
report from any process fails the job. `tools/tsan-suppressions.txt` lists
what ThreadSanitizer leaves out, and why. The system's protobuf isn't built
with ThreadSanitizer, and its headers lay classes out differently under it,
so the agent is built with `__SANITIZE_THREAD__` hidden (GCC only) and
`_Py_THREAD_SANITIZER` set, which CPython's headers read instead. Under
ThreadSanitizer the suite's waits are five times as long, and `test_fork`
doesn't check Python's multi-threaded fork warning, as ThreadSanitizer's own
thread sets it off. GitHub runs a schedule from a repository's default
branch only: until the workflow is there, it runs when a push changes it.

A test still running after five minutes prints every thread's stack
(`faulthandler_timeout` in `pyproject.toml`), and `wheel_check.py` stops the
suite after 20 minutes, so a hang fails with where it hung.

`python -m mock_console` (from `tests/`) runs the mock Console on its own
and prints its address, for pointing an agent at it by hand.
