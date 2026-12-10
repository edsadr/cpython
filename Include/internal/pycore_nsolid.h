#ifndef Py_INTERNAL_NSOLID_H
#define Py_INTERNAL_NSOLID_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

/* N|Solid hooks: where the interpreter tells N|Solid's agent, the _nsolid
   extension, about the process. When each start-up phase began, the exit
   code, finalization, fatal errors, and how long threads wait for the GIL.

   The agent is enabled by -X nsolid, or by NSOLID_COMMAND, NSOLID_GRPC,
   NSOLID_SAAS, NSOLID_OTLP or NSOLID_STATSD in the environment, as N|Solid
   for Node.js is (not with -E or -I). -X nsolid=0 disables it whatever the
   environment says. Until the agent installs its callbacks, a hook stores a
   value or does nothing: the interpreter behaves as upstream's. */

/* The start-up phases, in order. The earliest is the runtime's: before it,
   the monotonic clock isn't initialized on macOS and Windows. The agent
   reads when the process started from the operating system. */
typedef enum {
    _PyNSolid_MARK_RUNTIME_INIT = 0,    // _PyRuntime_Initialize() returned
    _PyNSolid_MARK_CORE_INIT,           // builtins and sys exist
    _PyNSolid_MARK_SITE_START,          // the site module's import began
    _PyNSolid_MARK_SITE_END,            // and ended
    _PyNSolid_MARK_INIT_DONE,           // the main interpreter is initialized
    _PyNSolid_MARK_MAIN_START,          // __main__ is about to run
    _PyNSolid_MARK_COUNT
} _PyNSolid_Mark;

/* What the agent installs. Either may be NULL. The agent keeps the struct
   alive: the interpreter holds a pointer to it. */
typedef struct {
    /* When the main interpreter finalizes, once: with the GIL, after the
       threading module's non-daemon threads ended and the atexit callbacks
       ran, while other threads still run and the interpreter is intact.
       has_exit_code is 0 when Python finalizes without exiting, as an
       embedder may; otherwise exit_code is what Py_RunMain() or Py_Exit()
       exits with, unless finalization itself fails (120). An unhandled
       KeyboardInterrupt ends the process by SIGINT, which a shell shows
       as 130 (128 + SIGINT): exit_code is 130 then. */
    void (*finalize)(int has_exit_code, int exit_code);
    /* On a fatal error (Py_FatalError() and the like), after Python wrote
       its report to fd and before the process aborts. msg may be NULL. The
       process may be in any state, without the GIL: write to fd, or do
       what is async-signal-safe, and return. */
    void (*fatal_error)(int fd, const char *msg);
} _PyNSolid_Callbacks;


/* Called by the interpreter. */

// Stores when a start-up phase began, by the monotonic clock: the first
// time only, so re-initializing an embedded interpreter keeps the process's.
extern void _PyNSolid_SetMark(_PyNSolid_Mark mark);
// Reads -X nsolid and the environment, and if the agent is enabled, starts
// it: imports _nsolid and calls _nsolid._start(). Called for the main
// interpreter before the site module is imported, so the agent sees the
// application's imports. An agent that fails to start is reported on
// stderr, and the application runs without it.
extern PyStatus _PyNSolid_Init(const PyConfig *config);
// The code the process exits with; the latest one wins.
extern void _PyNSolid_SetExitCode(int exit_code);
// Calls the agent's finalize callback, once, then forgets the callbacks.
extern void _PyNSolid_OnFinalize(void);
// Calls the agent's fatal_error callback. Async-signal-safe.
extern void _PyNSolid_OnFatalError(int fd, const char *msg);

// Whether take_gil() and drop_gil() count GIL wait and hold times. Read on
// every GIL switch, so a relaxed load of one int.
extern int _PyNSolid_gil_stats_enabled;

static inline int
_PyNSolid_GilStatsEnabled(void)
{
    return _Py_atomic_load_int_relaxed(&_PyNSolid_gil_stats_enabled);
}

struct _gil_runtime_state;
// The current thread took gil. wait_start is when it began waiting, or 0 if
// the GIL was free; drop_requested whether it asked the holder to drop it.
extern void _PyNSolid_GilTaken(struct _gil_runtime_state *gil,
                               PyTime_t wait_start, int drop_requested);
// The current thread is about to drop the GIL it holds.
extern void _PyNSolid_GilDropped(void);
// In a child after fork(): GIL statistics start again from zero.
extern void _PyNSolid_AfterForkChild(void);


/* For the agent. */

PyAPI_FUNC(int) _PyNSolid_IsEnabled(void);
// Copies the marks: monotonic nanoseconds, as time.monotonic_ns() reads
// them, and 0 for a phase the process didn't go through (no SITE_* with -S,
// no MAIN_START in an embedded interpreter).
PyAPI_FUNC(void) _PyNSolid_GetMarks(PyTime_t marks[_PyNSolid_MARK_COUNT]);
// Installs the agent's callbacks, or removes them with NULL.
PyAPI_FUNC(void) _PyNSolid_SetCallbacks(const _PyNSolid_Callbacks *callbacks);

/* What threads did with the main interpreter's GIL (and subinterpreters
   that share it) while GIL stats were enabled. A free-threaded build
   without the GIL counts nothing. The counts only grow; the agent reports
   differences. A hold counts when the thread drops the GIL, if stats were
   enabled when it took it. */
typedef struct {
    uint64_t acquisitions;  // times a thread took the GIL
    uint64_t contended;     // of those, after waiting for another thread
    uint64_t forced;        // of those, after asking the holder to drop it,
                            // because it held it longer than the switch
                            // interval (sys.getswitchinterval())
    PyTime_t wait_ns;       // total time threads waited for the GIL
    PyTime_t hold_ns;       // total time threads held it
} _PyNSolid_GilStats;

// Starts or stops counting; off at start-up. Starting doesn't reset the
// counts.
PyAPI_FUNC(void) _PyNSolid_SetGilStatsEnabled(int enabled);
PyAPI_FUNC(void) _PyNSolid_GetGilStats(_PyNSolid_GilStats *stats);

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_NSOLID_H */
