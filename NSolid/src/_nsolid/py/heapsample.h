// Heap sampling: allocations sampled as Python makes them, through a hook on
// its three memory domains (PyMem_SetAllocator: raw, mem and object).
//
// Each thread counts down the bytes it allocates to its next sample, a
// Poisson process of mean interval bytes, as V8's sampling heap profiler
// does. The allocation that crosses it is sampled: the code objects of the
// thread's own frames, read in place (py/unwind.h), become a path in a call
// tree, and its pointer is kept until it is freed. Frees check a small
// counting filter first, so most cost a load. At the end, what is still
// live estimates the heap by the stack that allocated it.
//
// tracemalloc hooks the same allocators. Started after this, it wraps the
// hook and gives it back when it stops. Started before, it would drop the
// hook when it stops, so heap sampling refuses to start under it (the
// caller checks, from Python). A hook something else still wraps when
// sampling stops stays in place, passing every call through.
//
// "With a thread state" below: the GIL, where there is one. Free-threaded
// builds sample too. Swapping the allocators while other threads allocate
// is what tracemalloc does there as well.
#pragma once

#define PY_SSIZE_T_CLEAN
#include <Python.h>

namespace nsolid::py {

// _nsolid._heap_sampling_start(interval, depth): with a thread state. Starts
// sampling every interval bytes on average, keeping depth frames of each
// stack. None, or why it can't (a str).
PyObject* HeapSamplingStart(PyObject* self, PyObject* const* args, Py_ssize_t nargs);

// _nsolid._heap_sampling_stop(): with a thread state. Stops it, and returns
// (nodes, samples, replaced). nodes: (parent index, code object or None,
// estimated live bytes) for each node of the call tree, the root first, a
// parent before its children; None is code with no Python frame. samples:
// (estimated bytes, node index, ordinal) for each live sample. replaced:
// whether something else holds an allocator in its place, so frees may
// have been missed. RuntimeError if none runs.
PyObject* HeapSamplingStop(PyObject* self, PyObject* noargs);

// _nsolid._heap_sampling_abort(): with a thread state. Stops one, if it runs, for
// nothing.
PyObject* HeapSamplingAbort(PyObject* self, PyObject* noargs);

// The same from C++: at shutdown and before fork().
void AbortHeapSampling();

}  // namespace nsolid::py
