// asyncio's event loops, timed through sys.monitoring.
//
// python/nsolid/_loops.py registers the callbacks below for PY_START and
// PY_RETURN on asyncio's Handle._run (every callback a loop runs, a task's
// steps included) and on the selectors' select() methods (the loop waiting
// for I/O), and for PY_UNWIND, which can only be set for every function.
// They run on the loop's thread, with the GIL, and only write atomics: T1
// reads them without the GIL, tick by tick, and reports a callback that runs
// past blockedLoopThreshold. uvloop's loops run neither, and aren't timed.
#pragma once

#include <Python.h>

#include <cstdint>
#include <vector>

#include "core/agent.h"
#include "core/otlp.h"

namespace nsolid::py {

// _nsolid._loop_codes(run, selects, main_ident): the code objects the
// callbacks are for, and the main thread, whose loop the metrics describe.
PyObject* LoopCodes(PyObject* self, PyObject* const* args, Py_ssize_t nargs);
// _nsolid._loop_enable(on): with the events switched on or off. Forgets
// the callbacks under way, whose ends the callbacks may not see.
PyObject* LoopEnable(PyObject* self, PyObject* on);
// sys.monitoring's callbacks: (code, offset), (code, offset, retval) and
// (code, offset, exception).
PyObject* LoopStart(PyObject* self, PyObject* const* args, Py_ssize_t nargs);
PyObject* LoopReturn(PyObject* self, PyObject* const* args, Py_ssize_t nargs);
PyObject* LoopUnwind(PyObject* self, PyObject* const* args, Py_ssize_t nargs);

// For T1, without the GIL.
void ReadLoops(std::vector<LoopThread>* out);
// See PythonBridge::MarkLoopReported().
bool MarkLoopReported(int slot, uint64_t serial);
uint64_t TakeLoopUnblocked(int slot, uint64_t serial);
void ReadLoopTotals(LoopSample* out);

// In a forked child: only the forking thread is left, so only its loop.
void ResetLoopsAfterFork();

}  // namespace nsolid::py
