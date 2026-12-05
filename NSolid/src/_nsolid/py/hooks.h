// The NodeSource CPython build's hooks (Include/internal/pycore_nsolid.h at
// the fork's root), found at run time, so one extension serves both that
// build and upstream CPython. On upstream CPython none are found.
#pragma once

#include <cstdint>
#include <map>
#include <string>

#include "core/otlp.h"

namespace nsolid::py {

struct Hooks {
  bool present = false;
  bool enabled = false;  // -X nsolid or an NSOLID_* variable turned the agent on
};

const Hooks& FindHooks();

// Start-up phases the build recorded, by name, in monotonic nanoseconds.
std::map<std::string, uint64_t> StartupMarks();

// The build calls these at finalization and on a fatal error.
using FinalizeFn = void (*)(int has_exit_code, int exit_code);
using FatalErrorFn = void (*)(int fd, const char* msg);
bool SetCallbacks(FinalizeFn finalize, FatalErrorFn fatal_error);
void ClearCallbacks();

bool EnableGilStats(bool on);
void ReadGil(GilSample* out);

}  // namespace nsolid::py
