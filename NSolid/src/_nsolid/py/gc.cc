#define PY_SSIZE_T_CLEAN
#include <Python.h>

#include "py/gc.h"

#include "core/process.h"

#include <time.h>

#include <atomic>
#include <mutex>
#include <vector>

namespace nsolid::py {

namespace {

// The pauses kept between two metrics samples, at most.
constexpr size_t kMaxPauses = 4096;

std::mutex mu;
GcSample totals;
uint64_t started_ns[3] = {0, 0, 0};
PyObject* callback = nullptr;
// The thread a collection runs on, between its start and stop callbacks.
std::atomic<uint64_t> collecting{0};

uint64_t Now() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + ts.tv_nsec;
}

long Item(PyObject* info, const char* key) {
  PyObject* v = PyDict_GetItemString(info, key);  // borrowed
  if (v == nullptr || !PyLong_Check(v)) return -1;
  return PyLong_AsLong(v);
}

// gc.callbacks entry: callback(phase, info).
PyObject* OnGc(PyObject*, PyObject* args) {
  PyObject *phase, *info;
  if (!PyArg_ParseTuple(args, "UO!", &phase, &PyDict_Type, &info)) return nullptr;
  long gen = Item(info, "generation");
  if (gen < 0 || gen > 2) Py_RETURN_NONE;
  if (PyUnicode_CompareWithASCIIString(phase, "start") == 0) {
    started_ns[gen] = Now();
    collecting = nsolid::NativeThreadId();
    Py_RETURN_NONE;
  }
  collecting = 0;
  uint64_t now = Now();
  long collected = Item(info, "collected"), uncollectable = Item(info, "uncollectable");
  std::lock_guard<std::mutex> lock(mu);
  totals.collections[gen]++;
  if (collected > 0) totals.collected[gen] += collected;
  if (uncollectable > 0) totals.uncollectable[gen] += uncollectable;
  if (started_ns[gen] != 0 && now >= started_ns[gen] && totals.pauses_us.size() < kMaxPauses)
    totals.pauses_us.push_back(static_cast<double>(now - started_ns[gen]) / 1000.0);
  started_ns[gen] = 0;
  Py_RETURN_NONE;
}

PyMethodDef on_gc_def = {"_nsolid_gc_callback", OnGc, METH_VARARGS,
                         "Counts collections for N|Solid's agent."};

}  // namespace

bool InstallGcCallback() {
  if (callback != nullptr) return true;
  PyObject* gc = PyImport_ImportModule("gc");
  if (gc == nullptr) return false;
  // Start from what the collector already did.
  PyObject* stats = PyObject_CallMethod(gc, "get_stats", nullptr);
  if (stats != nullptr && PyList_Check(stats)) {
    std::lock_guard<std::mutex> lock(mu);
    for (Py_ssize_t g = 0; g < PyList_GET_SIZE(stats) && g < 3; g++) {
      PyObject* d = PyList_GET_ITEM(stats, g);
      if (!PyDict_Check(d)) continue;
      long n;
      if ((n = Item(d, "collections")) > 0) totals.collections[g] = n;
      if ((n = Item(d, "collected")) > 0) totals.collected[g] = n;
      if ((n = Item(d, "uncollectable")) > 0) totals.uncollectable[g] = n;
    }
  }
  Py_XDECREF(stats);
  PyErr_Clear();
  PyObject* callbacks = PyObject_GetAttrString(gc, "callbacks");
  Py_DECREF(gc);
  if (callbacks == nullptr) return false;
  callback = PyCFunction_New(&on_gc_def, nullptr);
  int r = callback != nullptr ? PyList_Append(callbacks, callback) : -1;
  Py_DECREF(callbacks);
  if (r < 0) {
    Py_CLEAR(callback);
    return false;
  }
  std::lock_guard<std::mutex> lock(mu);
  totals.present = true;
  return true;
}

void RemoveGcCallback() {
  if (callback == nullptr) return;
  PyObject* gc = PyImport_ImportModule("gc");
  PyObject* callbacks = gc ? PyObject_GetAttrString(gc, "callbacks") : nullptr;
  if (callbacks != nullptr && PyList_Check(callbacks)) {
    for (Py_ssize_t i = PyList_GET_SIZE(callbacks) - 1; i >= 0; i--) {
      if (PyList_GET_ITEM(callbacks, i) == callback) PySequence_DelItem(callbacks, i);
    }
  }
  Py_XDECREF(callbacks);
  Py_XDECREF(gc);
  PyErr_Clear();
  Py_CLEAR(callback);
}

uint64_t GcThread() { return collecting; }

void ReadGc(GcSample* out) {
  std::lock_guard<std::mutex> lock(mu);
  *out = totals;
  totals.pauses_us.clear();
}

}  // namespace nsolid::py
