#include "py/hooks.h"

#include <dlfcn.h>

#include <atomic>

namespace nsolid::py {

namespace {

// Copies of the build's types; its header is internal to the interpreter.
constexpr int kMarkCount = 6;
const char* const kMarkNames[kMarkCount] = {
    "runtime_initialized",      // _PyRuntime_Initialize() returned
    "core_initialized",         // builtins and sys exist
    "site_started",             // the site module's import began
    "site_imported",            // and ended
    "interpreter_initialized",  // the main interpreter is initialized
    "main_started",             // __main__ is about to run
};

struct Callbacks {
  FinalizeFn finalize;
  FatalErrorFn fatal_error;
};

struct GilStats {
  uint64_t acquisitions, contended, forced;
  int64_t wait_ns, hold_ns;
};

struct Fns {
  int (*is_enabled)() = nullptr;
  void (*get_marks)(int64_t*) = nullptr;
  void (*set_callbacks)(const Callbacks*) = nullptr;
  void (*set_gil_stats_enabled)(int) = nullptr;
  void (*get_gil_stats)(GilStats*) = nullptr;
};

template <typename T>
void Find(T* fn, const char* name) {
  *fn = reinterpret_cast<T>(dlsym(RTLD_DEFAULT, name));
}

const Fns& Functions() {
  static const Fns fns = [] {
    Fns f;
    Find(&f.is_enabled, "_PyNSolid_IsEnabled");
    Find(&f.get_marks, "_PyNSolid_GetMarks");
    Find(&f.set_callbacks, "_PyNSolid_SetCallbacks");
    Find(&f.set_gil_stats_enabled, "_PyNSolid_SetGilStatsEnabled");
    Find(&f.get_gil_stats, "_PyNSolid_GetGilStats");
    return f;
  }();
  return fns;
}

Callbacks installed;
// Set by the thread that starts and stops the agent, read by the agent's.
std::atomic<bool> gil_on{false};

}  // namespace

const Hooks& FindHooks() {
  static const Hooks hooks = [] {
    Hooks h;
    const Fns& f = Functions();
    h.present = f.is_enabled != nullptr && f.get_marks != nullptr && f.set_callbacks != nullptr;
    h.enabled = h.present && f.is_enabled() != 0;
    return h;
  }();
  return hooks;
}

std::map<std::string, uint64_t> StartupMarks() {
  std::map<std::string, uint64_t> out;
  if (Functions().get_marks == nullptr) return out;
  int64_t marks[kMarkCount] = {0};
  Functions().get_marks(marks);
  for (int i = 0; i < kMarkCount; i++) {
    if (marks[i] > 0) out[kMarkNames[i]] = static_cast<uint64_t>(marks[i]);
  }
  return out;
}

bool SetCallbacks(FinalizeFn finalize, FatalErrorFn fatal_error) {
  if (Functions().set_callbacks == nullptr) return false;
  installed = {finalize, fatal_error};
  Functions().set_callbacks(&installed);
  return true;
}

void ClearCallbacks() {
  if (Functions().set_callbacks != nullptr) Functions().set_callbacks(nullptr);
}

bool EnableGilStats(bool on) {
  if (Functions().set_gil_stats_enabled == nullptr || Functions().get_gil_stats == nullptr)
    return false;
  Functions().set_gil_stats_enabled(on ? 1 : 0);
  gil_on.store(on, std::memory_order_relaxed);
  return true;
}

void ReadGil(GilSample* out) {
  if (!gil_on.load(std::memory_order_relaxed) || Functions().get_gil_stats == nullptr) return;
  GilStats s{};
  Functions().get_gil_stats(&s);
  out->present = true;
  out->acquisitions = s.acquisitions;
  out->contended = s.contended;
  out->forced = s.forced;
  out->wait_ns = s.wait_ns > 0 ? static_cast<uint64_t>(s.wait_ns) : 0;
  out->hold_ns = s.hold_ns > 0 ? static_cast<uint64_t>(s.hold_ns) : 0;
}

}  // namespace nsolid::py
