// An instance's attributes where the interpreter keeps them without a
// __dict__: their names are in the class's shared keys, their values in
// the object. Only the internal headers say where; heap snapshots name
// their edges with them (snapshot.cc).

#define Py_BUILD_CORE_MODULE 1
#include <Python.h>

#include "internal/pycore_dict.h"
#include "internal/pycore_object.h"

#include "py/attrs.h"

// The values array and the shared keys whose order it follows, or 0.
static int values_of(PyObject* o, PyDictValues** values, PyDictKeysObject** keys,
                     Py_ssize_t* capacity) {
  PyTypeObject* tp = Py_TYPE(o);
  if (!(tp->tp_flags & Py_TPFLAGS_HEAPTYPE)) return 0;
  PyDictKeysObject* k = ((PyHeapTypeObject*)tp)->ht_cached_keys;
  if (k == NULL || k->dk_kind != DICT_KEYS_SPLIT) return 0;
#if PY_VERSION_HEX >= 0x030D0000
  if (!(tp->tp_flags & Py_TPFLAGS_INLINE_VALUES)) return 0;
  PyDictValues* v = _PyObject_InlineValues(o);
  if (!v->valid) return 0;  // moved to a __dict__, which is an object of its own
  *capacity = v->capacity;
#else
  if (!(tp->tp_flags & Py_TPFLAGS_MANAGED_DICT)) return 0;
  PyDictOrValues dorv = *_PyObject_DictOrValuesPointer(o);
  if (!_PyDictOrValues_IsValues(dorv)) return 0;
  PyDictValues* v = _PyDictOrValues_GetValues(dorv);
  // 3.12 sizes the array for every key the class's shared keys can take.
  *capacity = k->dk_nentries + k->dk_usable;
#endif
  *values = v;
  *keys = k;
  return 1;
}

void nsolid_inline_attrs(PyObject* o, nsolid_attr_fn fn, void* arg) {
  PyDictValues* values;
  PyDictKeysObject* keys;
  Py_ssize_t capacity;
  if (!values_of(o, &values, &keys, &capacity)) return;
  Py_ssize_t n = keys->dk_nentries;
  if (n > capacity) n = capacity;
  PyDictUnicodeEntry* entries = DK_UNICODE_ENTRIES(keys);
  for (Py_ssize_t i = 0; i < n; i++) {
    PyObject* value = values->values[i];
    PyObject* name = entries[i].me_key;
    if (value != NULL && name != NULL && fn(name, value, arg) != 0) return;
  }
}

PyObject* nsolid_managed_dict(PyObject* o) {
  if (!(Py_TYPE(o)->tp_flags & Py_TPFLAGS_MANAGED_DICT)) return NULL;
#if PY_VERSION_HEX >= 0x030D0000
  return (PyObject*)_PyObject_GetManagedDict(o);
#else
  PyDictOrValues dorv = *_PyObject_DictOrValuesPointer(o);
  return _PyDictOrValues_IsValues(dorv) ? NULL : _PyDictOrValues_GetDict(dorv);
#endif
}
