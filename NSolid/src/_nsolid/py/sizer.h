#pragma once

#define PY_SSIZE_T_CLEAN
#include <Python.h>

#include <cstdint>
#include <unordered_map>

#if PY_VERSION_HEX >= 0x030D0000
// sys.getsizeof() without its argument parsing. Exported from 3.12 to 3.15;
// from 3.13 on, only the internal headers declare it.
extern "C" size_t _PySys_GetSizeOf(PyObject*);
#endif

namespace nsolid::py {

// An object's own bytes, as heap censuses and snapshots count them:
// sys.getsizeof() where the type's __sizeof__ is C code, and the type's
// basic size where it is Python. Runs none of the application's code.
// Holding the GIL (or the world stopped), and with the collector off:
// getsizeof can allocate.
class Sizer {
 public:
  Sizer() : name_(PyUnicode_InternFromString("__sizeof__")) {
    if (name_ != nullptr) object_sizeof_ = _PyType_Lookup(&PyBaseObject_Type, name_);
  }
  ~Sizer() { Py_XDECREF(name_); }
  Sizer(const Sizer&) = delete;
  Sizer& operator=(const Sizer&) = delete;

  // Throws std::bad_alloc.
  uint64_t Size(PyObject* o) {
    PyTypeObject* t = Py_TYPE(o);
    // Objects of one type often come together: one lookup for the run.
    if (t != last_type_) {
      last_ = &EntryFor(t);
      last_type_ = t;
    }
    Entry* e = last_;
    if (e->fixed != 0) return e->fixed;
    if (e->c_sizeof) {
      size_t n = _PySys_GetSizeOf(o);
      if (n != static_cast<size_t>(-1)) {
        // object.__sizeof__ on a type without items: the same for every one.
        if (e->object_sizeof && t->tp_itemsize == 0 && t->tp_is_gc == nullptr) e->fixed = n;
        return n;
      }
      PyErr_Clear();
    }
    return t->tp_basicsize > 0 ? static_cast<uint64_t>(t->tp_basicsize) : 0;
  }

 private:
  struct Entry {
    bool c_sizeof = false;
    bool object_sizeof = false;
    uint64_t fixed = 0;  // the size of every one, once known
  };

  Entry& EntryFor(PyTypeObject* t) {
    auto [it, added] = types_.try_emplace(t);
    if (added && name_ != nullptr) {
      PyObject* m = _PyType_Lookup(t, name_);  // borrowed; sets no error
      it->second.c_sizeof = m != nullptr && Py_IS_TYPE(m, &PyMethodDescr_Type);
      it->second.object_sizeof = m != nullptr && m == object_sizeof_;
    }
    return it->second;
  }

  PyObject* name_;
  PyObject* object_sizeof_ = nullptr;  // borrowed: object's own
  std::unordered_map<PyTypeObject*, Entry> types_;
  PyTypeObject* last_type_ = nullptr;
  Entry* last_ = nullptr;  // unordered_map keeps its entries where they are
};

}  // namespace nsolid::py
