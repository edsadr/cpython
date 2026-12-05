// Attaching a native thread to the main interpreter, per CPython version.
//
// 3.12: PyGILState_Ensure, guarded by _Py_IsFinalizing(). 3.13 and 3.14:
// Py_IsFinalizing(). 3.15+: a view of the main interpreter taken at start,
// and PyThreadState_EnsureFromView, which returns NULL during finalization
// instead of hanging. On every version the agent closes the gate at exit,
// before finalization stops threads that ask for the GIL.
#pragma once

#include <functional>

namespace nsolid::py {

// With the GIL, once, at start.
void InitAttach();
void CloseGate();
bool GateOpen();

// Runs fn with a thread state of the main interpreter. False if the gate is
// closed or the interpreter is finalizing: fn doesn't run.
bool WithThreadState(const std::function<void()>& fn);

}  // namespace nsolid::py
