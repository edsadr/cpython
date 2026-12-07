#define PY_SSIZE_T_CLEAN
#include <Python.h>

#include "py/heap.h"

#include <cstdint>
#include <new>
#include <unordered_map>
#include <vector>

#if PY_VERSION_HEX >= 0x030D0000
// sys.getsizeof() without its argument parsing. Exported from 3.12 to 3.15;
// from 3.13 on, only the internal headers declare it.
extern "C" size_t _PySys_GetSizeOf(PyObject*);
#endif

namespace nsolid::py {

namespace {

// Pointers, each once: open addressing, at most half full, so 16 to 32 bytes
// an object, where std::unordered_set takes 40 or more.
class PointerSet {
 public:
  // False if p was there already. Throws std::bad_alloc.
  bool Insert(PyObject* p) {
    if ((size_ + 1) * 2 > slots_.size()) Grow();
    const size_t mask = slots_.size() - 1;
    for (size_t i = Hash(p) & mask;; i = (i + 1) & mask) {
      if (slots_[i] == p) return false;
      if (slots_[i] == nullptr) {
        slots_[i] = p;
        size_++;
        return true;
      }
    }
  }

  size_t size() const { return size_; }

  // Room for n without growing. Throws std::bad_alloc.
  void Reserve(size_t n) {
    size_t slots = 1024;
    while (slots < n * 2) slots <<= 1;
    if (slots > slots_.size()) {
      std::vector<PyObject*> old(slots, nullptr);
      old.swap(slots_);
      size_ = 0;
      for (PyObject* p : old) {
        if (p != nullptr) Insert(p);
      }
    }
  }

 private:
  static size_t Hash(PyObject* p) {
    uint64_t x = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p) >> 4);
    x *= 0x9E3779B97F4A7C15ull;
    return static_cast<size_t>(x ^ (x >> 32));
  }

  void Grow() { Reserve(slots_.empty() ? 512 : slots_.size()); }

  std::vector<PyObject*> slots_;
  size_t size_ = 0;
};

// What the walk keeps: a reference to every object it counts, so that none
// goes away, or has its memory reused, before it is sized.
struct Walk {
  std::vector<PyObject*> tracked;
  // Each once, in the order the walk met them: objects made together sit
  // together, so counting them in that order reads memory in order.
  std::vector<PyObject*> untracked;
  PointerSet seen;
  // Untracked tuples and dicts still to traverse: they hold objects too.
  std::vector<PyObject*> pending;
  bool out_of_memory = false;
};

// tp_traverse's visitor: keeps the untracked objects it is shown. Nothing it
// does allocates a Python object, so it can run inside the collector's walk.
int Referent(PyObject* o, void* arg) {
  if (o == nullptr || PyObject_GC_IsTracked(o)) return 0;  // the walk counts it
  auto* walk = static_cast<Walk*>(arg);
  try {
    if (!walk->seen.Insert(o)) return 0;
    walk->untracked.push_back(o);
    Py_INCREF(o);
    if (PyObject_IS_GC(o) && Py_TYPE(o)->tp_traverse != nullptr) walk->pending.push_back(o);
  } catch (const std::bad_alloc&) {
    walk->out_of_memory = true;
    return 1;  // stops the traverse
  }
  return 0;
}

// An object's referents: what its tp_traverse shows, and a dict's keys,
// which a dict with only str keys leaves out (they can't make a cycle).
int Traverse(PyObject* o, Walk* walk) {
  if (Py_TYPE(o)->tp_traverse(o, Referent, walk) != 0) return 1;
  if (PyDict_Check(o)) {
    Py_ssize_t pos = 0;
    PyObject* key;
    PyObject* value;
    while (PyDict_Next(o, &pos, &key, &value)) {  // borrowed; allocates nothing
      if (Referent(key, walk) != 0) return 1;
    }
  }
  return 0;
}

// PyUnstable_GC_VisitObjects' callback: 0 stops the walk.
int Visit(PyObject* o, void* arg) {
  auto* walk = static_cast<Walk*>(arg);
  if (!PyObject_GC_IsTracked(o)) {
    // A free-threaded build can show untracked objects too.
    Referent(o, walk);
  } else {
    try {
      walk->tracked.push_back(o);
    } catch (const std::bad_alloc&) {
      walk->out_of_memory = true;
      return 0;
    }
    Py_INCREF(o);
    if (Traverse(o, walk) != 0) return 0;
  }
  while (!walk->out_of_memory && !walk->pending.empty()) {
    PyObject* p = walk->pending.back();
    walk->pending.pop_back();
    Traverse(p, walk);
  }
  return walk->out_of_memory ? 0 : 1;
}

// Counts and sizes by type: sys.getsizeof() where the type's __sizeof__ is
// C code, and the type's basic size where it is Python. A census runs none of
// the application's code.
class Tally {
 public:
  Tally() : name_(PyUnicode_InternFromString("__sizeof__")) {
    if (name_ != nullptr) object_sizeof_ = _PyType_Lookup(&PyBaseObject_Type, name_);
  }
  ~Tally() { Py_XDECREF(name_); }

  // Throws std::bad_alloc.
  void Add(PyObject* o) {
    PyTypeObject* t = Py_TYPE(o);
    // Objects of one type often come together: one lookup for the run.
    if (t != last_type_) {
      last_ = &EntryFor(t);
      last_type_ = t;
    }
    last_->count++;
    last_->size += Size(o, t, last_);
  }

  // [(type, count, size)], or null with an error set. The objects counted
  // hold their types while the walk's references last.
  PyObject* Rows() const {
    PyObject* rows = PyList_New(0);
    if (rows == nullptr) return nullptr;
    for (const auto& [type, e] : types_) {
      PyObject* row = Py_BuildValue("(OKK)", reinterpret_cast<PyObject*>(type), e.count, e.size);
      if (row == nullptr || PyList_Append(rows, row) < 0) {
        Py_XDECREF(row);
        Py_DECREF(rows);
        return nullptr;
      }
      Py_DECREF(row);
    }
    return rows;
  }

 private:
  struct Entry {
    unsigned long long count = 0;
    unsigned long long size = 0;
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

  static uint64_t Size(PyObject* o, PyTypeObject* t, Entry* e) {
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

  PyObject* name_;
  PyObject* object_sizeof_ = nullptr;  // borrowed: object's own
  std::unordered_map<PyTypeObject*, Entry> types_;
  PyTypeObject* last_type_ = nullptr;
  Entry* last_ = nullptr;  // unordered_map keeps its entries where they are
};

// (rows, tracked, untracked), or null with an error set.
PyObject* Count(Walk* walk) {
  Tally tally;
  try {
    for (PyObject* o : walk->tracked) tally.Add(o);
    for (PyObject* o : walk->untracked) tally.Add(o);
  } catch (const std::bad_alloc&) {
    return PyErr_NoMemory();
  }
  PyObject* rows = tally.Rows();
  if (rows == nullptr) return nullptr;
  return Py_BuildValue("(NKK)", rows, static_cast<unsigned long long>(walk->tracked.size()),
                       static_cast<unsigned long long>(walk->untracked.size()));
}

// The last census's counts: the next starts with room for a quarter more,
// as growing on the way costs a third of the walk. Only the worker takes a
// census, holding the GIL.
size_t last_tracked = 0;
size_t last_untracked = 0;

}  // namespace

PyObject* HeapCensus(PyObject*, PyObject*) {
  Walk walk;
  try {
    walk.tracked.reserve(last_tracked + last_tracked / 4);
    walk.untracked.reserve(last_untracked + last_untracked / 4);
    walk.seen.Reserve(last_untracked + last_untracked / 4);
  } catch (const std::bad_alloc&) {
    // It grows as it goes instead.
  }
  PyUnstable_GC_VisitObjects(Visit, &walk);
  walk.pending.clear();  // walk.untracked holds their references
  walk.seen = PointerSet();
  // Sizing allocates: a collection then would run finalizers, which are the
  // application's code, in the middle of the census.
  const int collecting = PyGC_Disable();
  PyObject* result = walk.out_of_memory ? PyErr_NoMemory() : Count(&walk);
  if (!walk.out_of_memory) {
    last_tracked = walk.tracked.size();
    last_untracked = walk.untracked.size();
  }
  for (PyObject* o : walk.tracked) Py_DECREF(o);
  for (PyObject* o : walk.untracked) Py_DECREF(o);
  if (collecting) PyGC_Enable();
  return result;
}

}  // namespace nsolid::py
