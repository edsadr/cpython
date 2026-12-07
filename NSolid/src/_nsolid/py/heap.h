// The heap census: live objects counted and sized by type.
//
// PyUnstable_GC_VisitObjects walks the objects the garbage collector tracks,
// the ones gc.get_objects() returns. Each one's tp_traverse then reaches the
// objects it holds that the collector doesn't track: str, bytes, int, float,
// and tuples and dicts that hold only those. Objects that only C code holds,
// outside any traverse function, are left out.
#pragma once

#define PY_SSIZE_T_CLEAN
#include <Python.h>

namespace nsolid::py {

// _nsolid._heap_census(): with the GIL. Returns (rows, tracked, untracked):
// rows is a list of (type, count, size), size being sys.getsizeof()'s sum;
// tracked and untracked count the objects of each kind. The application's
// threads wait while it runs: on the default build they need the GIL, and a
// free-threaded build stops them for the walk. It takes about 0.2 us and 8
// to 40 bytes an object: 0.6 s and 60 MB for 2.7 million.
PyObject* HeapCensus(PyObject* self, PyObject* noargs);

}  // namespace nsolid::py
