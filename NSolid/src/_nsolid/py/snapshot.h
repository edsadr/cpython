// Heap snapshots: every live object and what refers to what, in the
// .heapsnapshot layout V8 writes, so Chrome DevTools and the Console read
// them as they read N|Solid's JavaScript snapshots.
//
// The walk is the heap census's (heap.h): the objects the collector tracks,
// and the untracked objects their traverse functions reach. Each object is a
// node; each reference an edge, named where the reference has a name:
//
//   - a dict's entries: "property" edges named by their str keys, "element"
//     edges by small int keys, "internal" ones named [type] otherwise, and a
//     "hidden" edge to each key;
//   - a list's and a tuple's items: "element" edges;
//   - an instance's attributes kept without a __dict__, its __dict__, its
//     __slots__ and the members C types name, and the fields of functions,
//     types, cells and builtin methods: "property" edges;
//   - __class__: an "internal" edge, as V8's map;
//   - a weakref's referent: a "weak" edge;
//   - what else the object's traverse function shows: "hidden" edges.
//
// Node types: str is "string" (its text, up to 1,024 characters, the name);
// int, float, complex and bool are "number"; functions are "closure" and
// code objects "code", named by their qualified names; everything else is
// "object", named by its type's module and qualified name. Ids number the
// nodes in this snapshot only: unlike V8's, they don't follow an object
// from one snapshot to the next.
//
// The root holds "(modules)", whose edges are sys.modules by name, and
// "(other roots)": what nothing reaches from the modules, such as what only
// a running frame's locals hold, as frames are no objects until something
// asks for one. Redacted, str nodes are named "(redacted)", as are dict
// entries whose keys aren't interned (attribute and identifier names are),
// as N|Solid's V8 redacts string contents and dictionary keys.
#pragma once

#define PY_SSIZE_T_CLEAN
#include <Python.h>

#include <string>

namespace nsolid::py {

// With the GIL. Writes the snapshot's JSON to out; false with a Python error
// set. namer(type) gives an object node's name. The application's threads
// wait for the walk, as for a census, then run while the nodes are named,
// sized and written: with the collector off, as sizing allocates.
bool HeapSnapshot(bool redacted, PyObject* namer, std::string* out);

// _nsolid._heap_snapshot(redacted, namer) -> bytes.
PyObject* HeapSnapshotBytes(PyObject* self, PyObject* const* args, Py_ssize_t nargs);

}  // namespace nsolid::py
