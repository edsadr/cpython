// An instance's attributes kept without a __dict__ (attrs.c).
#pragma once

#define PY_SSIZE_T_CLEAN
#include <Python.h>

#ifdef __cplusplus
extern "C" {
#endif

// Returns non-zero to stop.
typedef int (*nsolid_attr_fn)(PyObject* name, PyObject* value, void* arg);

// Calls fn with each attribute (borrowed name and value) an object keeps
// in its inline values (3.13 and later) or its values array (3.12): an
// instance whose __dict__ hasn't been made. Allocates nothing.
void nsolid_inline_attrs(PyObject* o, nsolid_attr_fn fn, void* arg);

// The __dict__ the interpreter made for an instance whose class manages it
// (borrowed), or NULL.
PyObject* nsolid_managed_dict(PyObject* o);

#ifdef __cplusplus
}
#endif
