// CPython's garbage collector: a C function in gc.callbacks counts each
// collection and times its pause. The counts start from gc.get_stats() at
// install, so they are running totals since the process started.
#pragma once

#include <cstdint>

#include "core/otlp.h"

namespace nsolid::py {

// With the GIL. False with a Python error set.
bool InstallGcCallback();
// With the GIL.
void RemoveGcCallback();
// From any thread, without the GIL. Hands over the pauses since the last read.
void ReadGc(GcSample* out);
// From any thread: the native id of the thread a collection runs on, or 0.
uint64_t GcThread();

}  // namespace nsolid::py
