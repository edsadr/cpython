#define PY_SSIZE_T_CLEAN
#include <Python.h>

#include "py/attach.h"

#include <atomic>

namespace nsolid::py {

namespace {

std::atomic<bool> gate_open{false};

#if PY_VERSION_HEX >= 0x030F0000
PyInterpreterView* main_view = nullptr;
#else
bool Finalizing() {
#if PY_VERSION_HEX >= 0x030D0000
  return Py_IsFinalizing();
#else
  return _Py_IsFinalizing();
#endif
}
#endif

}  // namespace

void InitAttach() {
#if PY_VERSION_HEX >= 0x030F0000
  if (main_view == nullptr) main_view = PyInterpreterView_FromMain();
  if (main_view == nullptr) PyErr_Clear();
#endif
  gate_open = true;
}

void CloseGate() { gate_open = false; }
bool GateOpen() { return gate_open; }

bool WithThreadState(const std::function<void()>& fn) {
  if (!gate_open) return false;
#if PY_VERSION_HEX >= 0x030F0000
  if (main_view == nullptr) return false;
  PyThreadStateToken* token = PyThreadState_EnsureFromView(main_view);
  if (token == nullptr) return false;
  bool run = gate_open;
  if (run) fn();
  PyThreadState_Release(token);
  return run;
#else
  if (Finalizing()) return false;
  PyGILState_STATE state = PyGILState_Ensure();
  bool run = gate_open && !Finalizing();
  if (run) fn();
  PyGILState_Release(state);
  return run;
#endif
}

}  // namespace nsolid::py
