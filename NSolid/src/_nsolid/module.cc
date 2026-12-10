// _nsolid: the native half of N|Solid's agent for Python.
//
// The Python package (python/nsolid) reads the configuration and starts the
// agent through start(); the NodeSource CPython build calls _start() itself
// before importing site. Everything here runs with the GIL unless it says
// otherwise.
#define PY_SSIZE_T_CLEAN
#include <Python.h>

#include <grpc/grpc.h>
#include <pthread.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "core/agent.h"
#include "core/log.h"
#include "core/process.h"
#include "opentelemetry/proto/logs/v1/logs.pb.h"
#include "opentelemetry/proto/trace/v1/trace.pb.h"
#include "packages.pb.h"
#include "py/attach.h"
#include "py/crash.h"
#include "py/gc.h"
#include "py/heap.h"
#include "py/heapsample.h"
#include "py/hooks.h"
#include "py/loop.h"
#include "py/otel.h"
#include "py/sampler.h"
#include "py/snapshot.h"
#include "py/unwind.h"
#include "py/worker.h"

namespace {

using nsolid::Agent;
using nsolid::Config;
using nsolid::ExitInfo;
using nsolid::PatchValue;

// Exits wait this long for the Console to take the exit event.
constexpr auto kExitTimeout = std::chrono::milliseconds(2000);
// Under the signal handler's three seconds, with the wait for S().mu.
constexpr auto kCrashExitTimeout = std::chrono::milliseconds(1800);

std::string Utf8(PyObject* o) {
  if (o == nullptr || !PyUnicode_Check(o)) return {};
  Py_ssize_t n = 0;
  const char* s = PyUnicode_AsUTF8AndSize(o, &n);
  if (s == nullptr) {
    PyErr_Clear();
    return {};
  }
  return std::string(s, n);
}

// The current exception as "Type: message", cleared.
std::string TakeError() {
  PyObject* exc = PyErr_GetRaisedException();
  if (exc == nullptr) return "unknown error";
  std::string out = Py_TYPE(exc)->tp_name;
  PyObject* s = PyObject_Str(exc);
  if (s != nullptr) {
    std::string msg = Utf8(s);
    if (!msg.empty()) out += ": " + msg;
    Py_DECREF(s);
  }
  PyErr_Clear();
  Py_DECREF(exc);
  return out;
}

bool ToPatchValue(PyObject* v, PatchValue* out) {
  if (v == Py_None) {
    *out = std::monostate{};
  } else if (PyBool_Check(v)) {
    *out = v == Py_True;
  } else if (PyLong_Check(v)) {
    long long n = PyLong_AsLongLong(v);
    if (n == -1 && PyErr_Occurred()) return false;
    *out = static_cast<int64_t>(n);
  } else if (PyFloat_Check(v)) {
    *out = PyFloat_AsDouble(v);
  } else if (PyUnicode_Check(v)) {
    *out = Utf8(v);
  } else if (PyList_Check(v) || PyTuple_Check(v)) {
    std::vector<std::string> items;
    // A copy: without a GIL, another thread could change the caller's list
    // under the walk.
    PyObject* seq = PySequence_Tuple(v);
    if (seq == nullptr) return false;
    for (Py_ssize_t i = 0; i < PyTuple_GET_SIZE(seq); i++) {
      PyObject* item = PyTuple_GET_ITEM(seq, i);
      if (!PyUnicode_Check(item)) {
        Py_DECREF(seq);
        PyErr_SetString(PyExc_TypeError, "lists in the configuration hold strings");
        return false;
      }
      items.push_back(Utf8(item));
    }
    Py_DECREF(seq);
    *out = std::move(items);
  } else {
    PyErr_Format(PyExc_TypeError, "unsupported configuration value of type %s",
                 Py_TYPE(v)->tp_name);
    return false;
  }
  return true;
}

bool ToPatch(PyObject* dict, nsolid::Patch* out) {
  if (!PyDict_Check(dict)) {
    PyErr_SetString(PyExc_TypeError, "the configuration is a dict");
    return false;
  }
  PyObject *key, *value;
  Py_ssize_t pos = 0;
  while (PyDict_Next(dict, &pos, &key, &value)) {
    if (!PyUnicode_Check(key)) {
      PyErr_SetString(PyExc_TypeError, "configuration keys are strings");
      return false;
    }
    PatchValue v;
    if (!ToPatchValue(value, &v)) return false;
    out->emplace_back(Utf8(key), std::move(v));
  }
  return true;
}

std::vector<std::string> StringList(PyObject* o) {
  std::vector<std::string> out;
  if (o == nullptr || !(PyList_Check(o) || PyTuple_Check(o))) return out;
  PyObject* seq = PySequence_Fast(o, "");
  if (seq == nullptr) {
    PyErr_Clear();
    return out;
  }
  for (Py_ssize_t i = 0; i < PySequence_Fast_GET_SIZE(seq); i++) {
    PyObject* item = PySequence_Fast_GET_ITEM(seq, i);
    if (PyUnicode_Check(item)) out.push_back(Utf8(item));
  }
  Py_DECREF(seq);
  return out;
}

std::string DictStr(PyObject* d, const char* key) {
  return Utf8(PyDict_GetItemString(d, key));  // borrowed
}

// What the agent asks of the interpreter.
class Bridge : public nsolid::PythonBridge {
 public:
  void SetProvider(PyObject* provider) {
    Py_XINCREF(provider);
    Py_XSETREF(provider_, provider);
  }

  void StartWorker() { worker_.Start(); }

  // Without the GIL.
  void StopWorker() { worker_.Stop(); }
  void ForgetAfterFork() {
    worker_.ForgetAfterFork();
    new (&mu_) std::mutex();
  }

  // With the GIL, after StopWorker().
  void Release() { Py_CLEAR(provider_); }

  void Mark(const std::string& name) {
    std::lock_guard<std::mutex> lock(mu_);
    marks_.emplace(name, nsolid::MonotonicNs());
  }

  bool Post(std::function<void()> job) override { return worker_.Post(std::move(job)); }

  bool Packages(grpcagent::PackagesBody* out, std::string* error) override {
    if (provider_ == nullptr) {
      *error = "no package provider";
      return false;
    }
    PyObject* list = PyObject_CallMethod(provider_, "packages", nullptr);
    if (list == nullptr) {
      *error = TakeError();
      return false;
    }
    PyObject* seq = PySequence_Fast(list, "packages() returns a list");
    Py_DECREF(list);
    if (seq == nullptr) {
      *error = TakeError();
      return false;
    }
    for (Py_ssize_t i = 0; i < PySequence_Fast_GET_SIZE(seq); i++) {
      PyObject* d = PySequence_Fast_GET_ITEM(seq, i);
      if (!PyDict_Check(d)) continue;
      auto* p = out->add_packages();
      p->set_path(DictStr(d, "path"));
      p->set_name(DictStr(d, "name"));
      p->set_version(DictStr(d, "version"));
      p->set_main(DictStr(d, "main"));
      for (auto& s : StringList(PyDict_GetItemString(d, "dependencies"))) p->add_dependencies(s);
      p->set_required(PyObject_IsTrue(PyDict_GetItemString(d, "required") ?: Py_False) == 1);
      p->set_ecosystem(DictStr(d, "ecosystem"));
      for (auto& s : StringList(PyDict_GetItemString(d, "dependencyNames")))
        p->add_dependencynames(s);
      for (auto& s : StringList(PyDict_GetItemString(d, "modules"))) p->add_modules(s);
    }
    Py_DECREF(seq);
    return true;
  }

  bool SourceCode(const std::string& path, std::string* code, std::string* error) override {
    if (provider_ == nullptr) {
      *error = "no source provider";
      return false;
    }
    PyObject* r = PyObject_CallMethod(provider_, "source_code", "s#", path.data(),
                                      static_cast<Py_ssize_t>(path.size()));
    if (r == nullptr) {
      *error = TakeError();
      return false;
    }
    bool ok = false;
    if (PyBytes_Check(r)) {
      code->assign(PyBytes_AS_STRING(r), PyBytes_GET_SIZE(r));
      ok = true;
    } else if (r == Py_None) {
      *error = "not a source file this process loaded";
    } else {
      *error = "source_code() returns bytes or None";
    }
    Py_DECREF(r);
    return ok;
  }

  bool HeapCensus(uint32_t max_types, std::string* json, std::string* error) override {
    if (provider_ == nullptr) {
      *error = "no census provider";
      return false;
    }
    PyObject* r = PyObject_CallMethod(provider_, "heap_census", "I", max_types);
    if (r == nullptr) {
      *error = TakeError();
      return false;
    }
    bool ok = PyBytes_Check(r);
    if (ok) json->assign(PyBytes_AS_STRING(r), PyBytes_GET_SIZE(r));
    else *error = "heap_census() returns bytes";
    Py_DECREF(r);
    return ok;
  }

  bool HeapSnapshot(bool redacted, std::string* json, std::string* error) override {
    if (provider_ == nullptr) {
      *error = "no snapshot provider";
      return false;
    }
    // The provider names the types; the walk and the JSON are native, so
    // the snapshot is written once, where the agent sends it from.
    PyObject* namer = PyObject_GetAttrString(provider_, "type_name");
    if (namer == nullptr) {
      *error = TakeError();
      return false;
    }
    const bool ok = nsolid::py::HeapSnapshot(redacted, namer, json);
    Py_DECREF(namer);
    if (!ok) *error = TakeError();
    return ok;
  }

  int HeapWindowStart(const std::string& cmd, uint64_t interval, uint32_t depth,
                      std::string* error) override {
    if (provider_ == nullptr) {
      *error = "no heap provider";
      return 500;
    }
    PyObject* r = cmd == "heap_profile"
                      ? PyObject_CallMethod(provider_, "heap_profile_start", nullptr)
                      : PyObject_CallMethod(provider_, "heap_sampling_start", "KI",
                                            static_cast<unsigned long long>(interval), depth);
    if (r == nullptr) {
      *error = TakeError();
      return 500;
    }
    int code = 0;
    if (r != Py_None) {  // why it won't
      *error = Utf8(r);
      if (error->empty()) *error = "refused";
      code = 409;
    }
    Py_DECREF(r);
    return code;
  }

  bool HeapWindowStop(const std::string& cmd, std::string* json, std::string* error) override {
    if (provider_ == nullptr) {
      *error = "no heap provider";
      return false;
    }
    const std::string method = cmd == "heap_profile" ? "heap_profile_stop" : "heap_sampling_stop";
    PyObject* r = PyObject_CallMethod(provider_, method.c_str(), nullptr);
    if (r == nullptr) {
      *error = TakeError();
      return false;
    }
    bool ok = PyBytes_Check(r);
    if (ok) json->assign(PyBytes_AS_STRING(r), PyBytes_GET_SIZE(r));
    else *error = method + "() returns bytes";
    Py_DECREF(r);
    return ok;
  }

  // With the GIL, once the worker and the agent have stopped: a heap
  // profile or heap sampling they leave behind stops, or every allocation
  // would be traced or counted from then on.
  void AbortHeapWindows() {
    nsolid::py::AbortHeapSampling();
    if (provider_ == nullptr) return;
    PyObject* exc = PyErr_GetRaisedException();
    PyObject* r = PyObject_CallMethod(provider_, "heap_profile_abort", nullptr);
    if (r == nullptr) PyErr_Clear();
    Py_XDECREF(r);
    PyErr_SetRaisedException(exc);
  }

  void ReadGc(nsolid::GcSample* out) override { nsolid::py::ReadGc(out); }
  void ReadGil(nsolid::GilSample* out) override {
    nsolid::py::ReadGil(out);
    out->enabled = nsolid_gil_enabled();
    // A free-threaded build's GIL counts nothing while it is off: its
    // statistics go from when it is turned on.
    if (out->enabled == 0) out->present = false;
  }

  void ReadLoops(std::vector<nsolid::LoopThread>* out) override { nsolid::py::ReadLoops(out); }
  bool MarkLoopReported(int slot, uint64_t serial) override {
    return nsolid::py::MarkLoopReported(slot, serial);
  }
  uint64_t TakeLoopUnblocked(int slot, uint64_t serial) override {
    return nsolid::py::TakeLoopUnblocked(slot, serial);
  }
  void ReadLoopTotals(nsolid::LoopSample* out) override { nsolid::py::ReadLoopTotals(out); }

  void TrackLoops(bool on) override {
    worker_.Post([on] {
      PyObject* loops = PyImport_ImportModule("nsolid._loops");
      PyObject* r = loops ? PyObject_CallMethod(loops, "apply", "O", on ? Py_True : Py_False)
                          : nullptr;
      if (r == nullptr) nsolid::Debug("asyncioTracking not applied: %s", TakeError().c_str());
      Py_XDECREF(r);
      Py_XDECREF(loops);
    });
  }

  std::unique_ptr<nsolid::StackSampler> NewSampler(std::string* error) override {
    return nsolid::py::NewSampler(worker_.native_id(), error);
  }

  std::map<uint64_t, std::string> ThreadNames() override {
    std::map<uint64_t, std::string> names;
    // Only if the app imported it: a thread it didn't start has no name.
    PyObject* key = PyUnicode_FromString("threading");
    PyObject* threading = key ? PyImport_GetModule(key) : nullptr;
    Py_XDECREF(key);
    PyObject* list = threading ? PyObject_CallMethod(threading, "enumerate", nullptr) : nullptr;
    PyObject* seq = list ? PySequence_Fast(list, "threading.enumerate()") : nullptr;
    for (Py_ssize_t i = 0; seq != nullptr && i < PySequence_Fast_GET_SIZE(seq); i++) {
      PyObject* t = PySequence_Fast_GET_ITEM(seq, i);
      PyObject* id = PyObject_GetAttrString(t, "native_id");
      PyObject* name = PyObject_GetAttrString(t, "name");
      if (id != nullptr && PyLong_Check(id) && name != nullptr && PyUnicode_Check(name))
        names[PyLong_AsUnsignedLongLong(id)] = Utf8(name);
      Py_XDECREF(id);
      Py_XDECREF(name);
      PyErr_Clear();
    }
    Py_XDECREF(seq);
    Py_XDECREF(list);
    Py_XDECREF(threading);
    PyErr_Clear();
    return names;
  }

  std::map<std::string, uint64_t> StartupMarks() override {
    auto marks = nsolid::py::StartupMarks();
    std::lock_guard<std::mutex> lock(mu_);
    for (const auto& [k, v] : marks_) marks.emplace(k, v);
    return marks;
  }

 private:
  nsolid::py::Worker worker_;
  PyObject* provider_ = nullptr;  // touched only with a thread state
  std::mutex mu_;
  std::map<std::string, uint64_t> marks_;
};

struct State {
  std::mutex mu;
  std::unique_ptr<Agent> agent;
  Bridge bridge;
  ExitInfo exit_error;
  bool have_exit_error = false;
  // Across a fork: the agent stopped before it, to start again after.
  bool forking = false;
  // Why the agent is off in this process after a fork, said once: see
  // ChildAfterRawFork() and AfterFork().
  std::atomic<const char*> orphaned{nullptr};
  bool launching = false;  // Start() is between its check and Launch()
  // Why gRPC was still running at the last fork(), if it was, and when a
  // fork() last gave up on a connection attempt: see BeforeFork().
  const char* grpc_running = nullptr;
  uint64_t gave_up_ns = 0;
  Config fork_config;
  nsolid::RuntimeInfo fork_runtime;
  std::string fork_id;
};

State& S() {
  static State* s = new State;  // never destroyed: threads may outlive module teardown
  return *s;
}

void WarnIfOrphaned();

// Shuts the agent down: the exit event first if exit is set. With the GIL.
void Shutdown(const ExitInfo* exit) {
  std::unique_ptr<Agent> agent;
  {
    std::lock_guard<std::mutex> lock(S().mu);
    agent = std::move(S().agent);
  }
  if (!agent) return;
  nsolid::py::StopCrashWatcher();
  nsolid::py::SetCrashAgent("");
  nsolid::py::CloseGate();
  nsolid::py::RemoveGcCallback();
  nsolid::py::EnableGilStats(false);
  nsolid::py::ClearCallbacks();
  Py_BEGIN_ALLOW_THREADS
  // The worker may be waiting for the GIL this thread just let go of.
  S().bridge.StopWorker();
  if (exit != nullptr) agent->Exit(*exit, kExitTimeout);
  agent->Stop();
  agent.reset();
  Py_END_ALLOW_THREADS
  S().bridge.AbortHeapWindows();
  S().bridge.Release();
}

ExitInfo ExitWith(bool has_code, int code) {
  ExitInfo info;
  {
    std::lock_guard<std::mutex> lock(S().mu);
    if (S().have_exit_error) info = S().exit_error;
  }
  // A signal's exit keeps its number; otherwise the build's code wins.
  if (has_code && info.signal.empty()) info.code = code;
  return info;
}

// The NodeSource build calls this once the main interpreter finalizes.
void OnFinalize(int has_exit_code, int exit_code) {
  WarnIfOrphaned();
  ExitInfo info = ExitWith(has_exit_code != 0, exit_code);
  Shutdown(&info);
}

// The NodeSource build calls this on a fatal error, after Python's report.
// Anything here must be async-signal-safe; the crash record comes later.
void OnFatalError(int fd, const char* msg) {}

// From the crash watcher's thread, while the crashed thread waits in the
// signal handler: the record as the agent's exit event. The crashed thread
// may hold S().mu, so this waits for it only a while.
bool SendCrash(const nsolid::CrashRecord& r) {
  std::unique_lock<std::mutex> lock(S().mu, std::defer_lock);
  for (int i = 0; i < 100 && !lock.try_lock(); i++)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  if (!lock.owns_lock() || !S().agent || S().agent->id() != r.agent_id) return false;
  ExitInfo info;
  info.code = r.signal;
  info.signal = r.signal_name;
  info.error_message = r.message;
  info.error_stack = r.stack;
  return S().agent->Exit(info, kCrashExitTimeout);
}

// Starts an agent and makes it the process's. With the GIL.
bool Launch(Config config, nsolid::RuntimeInfo runtime, const std::string& id,
            std::string* error) {
  auto agent = Agent::Create(std::move(config), std::move(runtime), &S().bridge, error, id);
  if (!agent) return false;
  nsolid::py::InitAttach();
  std::string why;
  if (!nsolid::py::InitSampler(&why)) nsolid::Debug("no CPU profiles: %s", why.c_str());
  agent->set_crash_dir(nsolid::py::InstallCrashHandlers());
  nsolid::py::SetCrashAgent(agent->id());
  nsolid::py::StartCrashWatcher(SendCrash);
  S().bridge.StartWorker();
  agent->Start();
  std::lock_guard<std::mutex> lock(S().mu);
  S().agent = std::move(agent);
  return true;
}

PyObject* Start(PyObject*, PyObject* args) {
  WarnIfOrphaned();
  PyObject *config_dict, *runtime_dict, *provider;
  if (!PyArg_ParseTuple(args, "O!O!O", &PyDict_Type, &config_dict, &PyDict_Type, &runtime_dict,
                        &provider))
    return nullptr;
  {
    std::lock_guard<std::mutex> lock(S().mu);
    if (S().agent) return PyUnicode_FromString(S().agent->id().c_str());
    // nsolid.start() lets one thread in at a time. Without a GIL, a second
    // caller of this one would otherwise launch a second agent.
    if (S().launching) {
      PyErr_SetString(PyExc_RuntimeError, "the agent is starting on another thread");
      return nullptr;
    }
    S().launching = true;
  }
  struct Launched {
    ~Launched() {
      std::lock_guard<std::mutex> lock(S().mu);
      S().launching = false;
    }
  } launched;
  nsolid::Patch patch;
  if (!ToPatch(config_dict, &patch)) return nullptr;
  Config config;
  std::string error;
  if (!nsolid::ApplyPatch(&config, patch, &error)) {
    PyErr_SetString(PyExc_ValueError, error.c_str());
    return nullptr;
  }
  nsolid::RuntimeInfo runtime;
  runtime.name = DictStr(runtime_dict, "name");
  runtime.version = DictStr(runtime_dict, "version");
  runtime.flags = StringList(PyDict_GetItemString(runtime_dict, "flags"));
  runtime.description = DictStr(runtime_dict, "description");
  runtime.exec_path = DictStr(runtime_dict, "exec_path");
  runtime.main = DictStr(runtime_dict, "main");
  if (PyObject* versions = PyDict_GetItemString(runtime_dict, "versions");
      versions && PyDict_Check(versions)) {
    PyObject *k, *v;
    Py_ssize_t pos = 0;
    while (PyDict_Next(versions, &pos, &k, &v)) runtime.versions[Utf8(k)] = Utf8(v);
  }
  runtime.pid = static_cast<uint32_t>(getpid());

  S().bridge.SetProvider(provider);
  S().bridge.Mark("agent_started");
  if (!Launch(std::move(config), std::move(runtime), "", &error)) {
    PyErr_SetString(PyExc_ValueError, error.c_str());
    return nullptr;
  }
  if (!nsolid::py::InstallGcCallback()) PyErr_Clear();
  if (nsolid::py::FindHooks().present) {
    nsolid::py::SetCallbacks(OnFinalize, OnFatalError);
    nsolid::py::EnableGilStats(true);
  }
  std::lock_guard<std::mutex> lock(S().mu);
  nsolid::Debug("agent %s started", S().agent->id().c_str());
  return PyUnicode_FromString(S().agent->id().c_str());
}

// os.register_at_fork's before: no thread of the agent's, and none of
// gRPC's, may run across fork(), or the child inherits locks nobody will
// release. So the agent stops, and gRPC shuts down whole. It can't while a
// connection attempt is in progress: the agent lets one finish, for up to
// 2 s. If gRPC is still running at fork() (a Console that accepts the
// connection and never answers), the child leaves it alone: see AfterFork().
PyObject* BeforeFork(PyObject*, PyObject*) {
  constexpr uint64_t kMs = 1000000;
  std::unique_ptr<Agent> agent;
  uint64_t gave_up_ns;
  {
    std::lock_guard<std::mutex> lock(S().mu);
    if (!S().agent) Py_RETURN_NONE;
    agent = std::move(S().agent);
    S().forking = true;
    S().fork_config = agent->config();
    S().fork_runtime = agent->runtime();
    S().fork_id = agent->id();
    gave_up_ns = S().gave_up_ns;
  }
  nsolid::py::CloseGate();
  nsolid::py::StopCrashWatcher();
  const char* running = nullptr;
  Py_BEGIN_ALLOW_THREADS
  S().bridge.StopWorker();
  agent->Stop();
  // An attempt given up on at an earlier fork() keeps gRPC up until it
  // times out, 20 s at most: no use waiting for this one until then.
  const bool hopeless = gave_up_ns != 0 && nsolid::MonotonicNs() - gave_up_ns < 20000 * kMs;
  const bool connecting = !agent->FinishConnecting(hopeless ? 0 : 2000);
  if (connecting) nsolid::Debug("still connecting at fork()");
  if (connecting && !hopeless) gave_up_ns = nsolid::MonotonicNs();
  agent.reset();
  // Our own hold on gRPC, released last and waited for: its timer and
  // executor threads end here. Since 1.8x some are still on their way out
  // when it returns, so the wait goes on until they are gone.
  grpc_shutdown_blocking();
  // grpc_shutdown is the thread that finishes a shutdown begun on one of
  // gRPC's own, holding gRPC's init lock as it does.
  static const char* const kGrpcThreads[] = {"event_engine",    "grpc_global_tim", "lifeguard",
                                             "default-executo", "resolver-execut", "timer_manager",
                                             "grpc_shutdown"};
  // gRPC is down once it is no longer initialized and its threads have
  // ended, usually within milliseconds; under load, it can take seconds.
  // A connection attempt left going keeps it up until the attempt times
  // out: no use waiting then.
  const uint64_t started = nsolid::MonotonicNs();
  const uint64_t deadline = started + (connecting || hopeless ? 0 : 3000 * kMs);
  bool initialized, threads;
  std::string left;
  for (;;) {
    left.clear();
    threads = !nsolid::WaitForThreadsToEnd(kGrpcThreads, std::size(kGrpcThreads), 0, &left);
    initialized = grpc_is_initialized() != 0;
    if ((!initialized && !threads) || nsolid::MonotonicNs() >= deadline) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  if (initialized || threads) {
    nsolid::Debug("gRPC still running at fork()%s: %s", initialized ? " (still initialized)" : "",
                  left.c_str());
    running = connecting ? "it was forked while gRPC was still connecting to the Console"
                         : "it was forked while gRPC was still shutting down";
  } else if (nsolid::MonotonicNs() - started > 100 * kMs) {
    nsolid::Debug("gRPC took %llu ms to shut down at fork()",
                  static_cast<unsigned long long>((nsolid::MonotonicNs() - started) / kMs));
  }
  Py_END_ALLOW_THREADS
  // Its window ended with the agent: neither side of the fork gets it.
  S().bridge.AbortHeapWindows();
  std::lock_guard<std::mutex> lock(S().mu);
  S().grpc_running = running;
  S().gave_up_ns = gave_up_ns;
  Py_RETURN_NONE;
}

// Restarts the agent that BeforeFork() stopped: the parent keeps its id,
// the child is a new process and takes a new one. Not in a child forked
// while gRPC was still running: its gRPC may hold locks for threads that
// aren't there, and would hang. The agent is off in that child.
PyObject* AfterFork(bool child) {
  Config config;
  nsolid::RuntimeInfo runtime;
  std::string id;
  {
    std::lock_guard<std::mutex> lock(S().mu);
    if (!S().forking) Py_RETURN_NONE;
    S().forking = false;
    if (child && S().grpc_running != nullptr) {
      S().orphaned.store(S().grpc_running);
      Py_RETURN_NONE;
    }
    config = S().fork_config;
    runtime = S().fork_runtime;
    id = child ? "" : S().fork_id;
    if (child) S().have_exit_error = false;
  }
  grpc_init();
  if (child) {
    runtime.pid = static_cast<uint32_t>(getpid());
    S().bridge.Mark("agent_started");
  }
  std::string error;
  if (!Launch(std::move(config), std::move(runtime), id, &error)) {
    nsolid::Warn("the agent didn't restart after fork(): %s", error.c_str());
    Py_RETURN_NONE;
  }
  std::lock_guard<std::mutex> lock(S().mu);
  return PyUnicode_FromString(S().agent->id().c_str());
}

PyObject* AfterForkParent(PyObject*, PyObject*) { return AfterFork(false); }
PyObject* AfterForkChild(PyObject*, PyObject*) { return AfterFork(true); }

// pthread_atfork's child handler, for every fork(), os.fork()'s included:
// a fork() without Python's fork hooks, such as uWSGI's without
// --py-call-uwsgi-fork-hooks, leaves the child a copy of an agent whose
// threads aren't there and whose locks may be held for good. The agent is
// off in that child: its copy is leaked, never touched again. Only the
// forking thread runs here, so plain stores do, and write() says why.
void ChildAfterRawFork() {
  // Whatever the agent does next: the other threads' loops are gone.
  nsolid::py::ResetLoopsAfterFork();
  State& s = S();
  if (s.forking) return;  // BeforeFork() ran: AfterFork() restarts it
  new (&s.mu) std::mutex();
  s.launching = false;
  if (!s.agent) return;
  (void)s.agent.release();
  s.bridge.ForgetAfterFork();
  nsolid::py::ForgetCrashWatcherAfterFork();
  s.orphaned.store(
      "it was forked without Python's fork hooks (under uWSGI, run with "
      "--py-call-uwsgi-fork-hooks)");
}

// Says once, when Python first calls in or the process exits, that the
// agent is off after such a fork. Not from the fork itself: a child that
// goes on to exec() another program shouldn't print it.
void WarnIfOrphaned() {
  const char* why = S().orphaned.exchange(nullptr);
  if (why == nullptr) return;
  nsolid::Warn("the agent is off in this process (pid %d): %s", static_cast<int>(getpid()), why);
}

PyObject* Stop(PyObject*, PyObject*) {
  Shutdown(nullptr);
  Py_RETURN_NONE;
}

PyObject* AtExit(PyObject*, PyObject*) {
  WarnIfOrphaned();
  // Upstream CPython: the exit code isn't known here; an uncaught
  // exception's is (set_exit_error).
  ExitInfo info = ExitWith(false, 0);
  Shutdown(&info);
  Py_RETURN_NONE;
}

PyObject* SetExitError(PyObject*, PyObject* args, PyObject* kwargs) {
  static const char* kw[] = {"code", "signal", "message", "stack", nullptr};
  int code;
  const char *signal = "", *message = "", *stack = "";
  if (!PyArg_ParseTupleAndKeywords(args, kwargs, "i|sss", const_cast<char**>(kw), &code, &signal,
                                   &message, &stack))
    return nullptr;
  std::lock_guard<std::mutex> lock(S().mu);
  S().exit_error = {code, signal, message, stack};
  S().have_exit_error = true;
  Py_RETURN_NONE;
}

PyObject* PatchConfig(PyObject*, PyObject* dict) {
  nsolid::Patch patch;
  if (!ToPatch(dict, &patch)) return nullptr;
  std::string error;
  Agent* agent;
  {
    std::lock_guard<std::mutex> lock(S().mu);
    agent = S().agent.get();
    if (agent == nullptr) {
      PyErr_SetString(PyExc_RuntimeError, "the agent isn't running");
      return nullptr;
    }
    if (!agent->Patch(patch, &error)) {
      PyErr_SetString(PyExc_ValueError, error.c_str());
      return nullptr;
    }
  }
  Py_RETURN_NONE;
}

PyObject* GetConfig(PyObject*, PyObject*) {
  Config c;
  {
    std::lock_guard<std::mutex> lock(S().mu);
    if (!S().agent) Py_RETURN_NONE;
    c = S().agent->config();
  }
  PyObject* tags = PyList_New(0);
  for (const auto& t : c.tags) {
    PyObject* s = PyUnicode_FromString(t.c_str());
    PyList_Append(tags, s);
    Py_DECREF(s);
  }
  return Py_BuildValue(
      "{s:s,s:s,s:s,s:s,s:s,s:N,s:K,s:K,s:K,s:O,s:O,s:O,s:d,s:O,s:O,s:O,s:O,s:O,s:K}", "app",
      c.app.c_str(),
      "appVersion", c.app_version.c_str(), "hostname", c.hostname.c_str(), "env", c.env.c_str(),
      "grpc", c.grpc.c_str(), "tags", tags, "interval",
      static_cast<unsigned long long>(c.interval), "blockedLoopThreshold",
      static_cast<unsigned long long>(c.blocked_loop_threshold), "gilHoldThreshold",
      static_cast<unsigned long long>(c.gil_hold_threshold), "pauseMetrics",
      c.pause_metrics ? Py_True : Py_False, "tracingEnabled",
      c.tracing_enabled ? Py_True : Py_False, "assetsEnabled",
      c.assets_enabled ? Py_True : Py_False, "traceSampleRate", c.trace_sample_rate,
      "sourceCodeEnabled", c.source_code_enabled ? Py_True : Py_False, "redactSnapshots",
      c.redact_snapshots ? Py_True : Py_False, "grpcInsecure",
      c.grpc_insecure ? Py_True : Py_False, "asyncioTracking",
      c.asyncio_tracking ? Py_True : Py_False, "contCpuProfile",
      c.cont_cpu_profile ? Py_True : Py_False, "contCpuProfileInterval",
      static_cast<unsigned long long>(c.cont_cpu_profile_interval));
}

PyObject* Status(PyObject*, PyObject*) {
  WarnIfOrphaned();
  nsolid::AgentStatus s;
  std::string id;
  {
    std::lock_guard<std::mutex> lock(S().mu);
    if (!S().agent) Py_RETURN_NONE;
    s = S().agent->status();
    id = S().agent->id();
  }
  using ull = unsigned long long;
  return Py_BuildValue(
      "{s:s,s:O,s:K,s:K,s:K,s:K,s:K,s:K,s:K,s:K,s:K,s:K}", "id", id.c_str(), "connected",
      s.connected ? Py_True : Py_False, "sessions", static_cast<ull>(s.sessions), "commands",
      static_cast<ull>(s.commands), "exports_ok", static_cast<ull>(s.exports_ok),
      "exports_failed", static_cast<ull>(s.exports_failed), "metrics_exports",
      static_cast<ull>(s.metrics_exports), "logs_sent", static_cast<ull>(s.logs_sent),
      "logs_dropped", static_cast<ull>(s.logs_dropped), "spans_sent",
      static_cast<ull>(s.spans_sent), "spans_dropped", static_cast<ull>(s.spans_dropped),
      "profiles_sent", static_cast<ull>(s.profiles_sent));
}

// log(scope, time_ns, observed_ns, severity, severity_text, body, attributes,
//     trace_id, span_id, flags) -> whether the agent took it
PyObject* Log(PyObject*, PyObject* args) {
  WarnIfOrphaned();
  PyObject *scope, *severity_text, *body, *attributes;
  unsigned long long time_ns, observed_ns;
  int severity;
  const char *trace_id, *span_id;
  Py_ssize_t trace_len, span_len;
  unsigned int flags;
  if (!PyArg_ParseTuple(args, "UKKiUOOy#y#I", &scope, &time_ns, &observed_ns, &severity,
                        &severity_text, &body, &attributes, &trace_id, &trace_len, &span_id,
                        &span_len, &flags))
    return nullptr;
  opentelemetry::proto::logs::v1::LogRecord record;
  record.set_time_unix_nano(time_ns);
  record.set_observed_time_unix_nano(observed_ns);
  if (severity >= 0 && severity <= 24) {
    record.set_severity_number(
        static_cast<opentelemetry::proto::logs::v1::SeverityNumber>(severity));
  }
  record.set_severity_text(nsolid::py::OtlpString(severity_text));
  nsolid::py::ToAnyValue(body, record.mutable_body());
  nsolid::py::ToAttributes(attributes, record.mutable_attributes());
  if (trace_len == 16 && span_len == 8) {
    record.set_trace_id(trace_id, 16);
    record.set_span_id(span_id, 8);
    record.set_flags(flags & 0xff);
  }
  std::string scope_name = nsolid::py::OtlpString(scope);
  // Held across AddLog, so Shutdown() can't destroy the agent under it.
  std::lock_guard<std::mutex> lock(S().mu);
  if (!S().agent) Py_RETURN_FALSE;
  S().agent->AddLog(scope_name, std::move(record));
  Py_RETURN_TRUE;
}

// The share of traces to send: traceSampleRate with tracingEnabled, else 0.
PyObject* TraceRate(PyObject*, PyObject*) {
  double rate = 0;
  {
    std::lock_guard<std::mutex> lock(S().mu);
    if (S().agent) {
      Config c = S().agent->config();
      if (c.tracing_enabled) rate = c.trace_sample_rate;
    }
  }
  return PyFloat_FromDouble(rate);
}

bool Id(PyObject* bytes, size_t size, std::string* out) {
  if (!PyBytes_Check(bytes) || static_cast<size_t>(PyBytes_GET_SIZE(bytes)) != size) return false;
  out->assign(PyBytes_AS_STRING(bytes), size);
  return true;
}

// span(scope, scope_version, trace_id, span_id, parent_span_id, trace_state,
//      flags, name, kind, start_ns, end_ns, attributes, events, links,
//      status_code, status_message, dropped_attributes, dropped_events,
//      dropped_links) -> whether the agent took it
//
// events: (name, time_ns, attributes) each; links: (trace_id, span_id,
// trace_state, flags, attributes) each. kind and status_code are OTLP's.
PyObject* SpanFn(PyObject*, PyObject* args) {
  WarnIfOrphaned();
  namespace tr = opentelemetry::proto::trace::v1;
  PyObject *scope, *scope_version, *trace_id, *span_id, *parent_id, *trace_state, *name;
  PyObject *attributes, *events, *links, *status_message;
  unsigned int flags, dropped_attributes, dropped_events, dropped_links;
  int kind, status_code;
  unsigned long long start_ns, end_ns;
  if (!PyArg_ParseTuple(args, "UUSSSUIUiKKOOOiUIII", &scope, &scope_version, &trace_id, &span_id,
                        &parent_id, &trace_state, &flags, &name, &kind, &start_ns, &end_ns,
                        &attributes, &events, &links, &status_code, &status_message,
                        &dropped_attributes, &dropped_events, &dropped_links))
    return nullptr;
  tr::Span span;
  if (!Id(trace_id, 16, span.mutable_trace_id()) || !Id(span_id, 8, span.mutable_span_id())) {
    PyErr_SetString(PyExc_ValueError, "trace_id takes 16 bytes and span_id 8");
    return nullptr;
  }
  if (PyBytes_GET_SIZE(parent_id) != 0 && !Id(parent_id, 8, span.mutable_parent_span_id())) {
    PyErr_SetString(PyExc_ValueError, "parent_span_id takes 8 bytes, or none");
    return nullptr;
  }
  span.set_trace_state(nsolid::py::OtlpString(trace_state));
  span.set_flags(flags);
  span.set_name(nsolid::py::OtlpString(name));
  if (kind >= 0 && kind <= 5) span.set_kind(static_cast<tr::Span::SpanKind>(kind));
  span.set_start_time_unix_nano(start_ns);
  span.set_end_time_unix_nano(end_ns);
  nsolid::py::ToAttributes(attributes, span.mutable_attributes());
  span.set_dropped_attributes_count(dropped_attributes);
  span.set_dropped_events_count(dropped_events);
  span.set_dropped_links_count(dropped_links);

  PyObject* seq = PySequence_Fast(events, "events must be a sequence");
  if (seq == nullptr) return nullptr;
  for (Py_ssize_t i = 0; i < PySequence_Fast_GET_SIZE(seq); i++) {
    PyObject *ev_name, *ev_attrs;
    unsigned long long ev_time;
    if (!PyArg_ParseTuple(PySequence_Fast_GET_ITEM(seq, i), "UKO", &ev_name, &ev_time, &ev_attrs)) {
      Py_DECREF(seq);
      return nullptr;
    }
    auto* ev = span.add_events();
    ev->set_name(nsolid::py::OtlpString(ev_name));
    ev->set_time_unix_nano(ev_time);
    nsolid::py::ToAttributes(ev_attrs, ev->mutable_attributes());
  }
  Py_DECREF(seq);

  seq = PySequence_Fast(links, "links must be a sequence");
  if (seq == nullptr) return nullptr;
  for (Py_ssize_t i = 0; i < PySequence_Fast_GET_SIZE(seq); i++) {
    PyObject *l_trace, *l_span, *l_state, *l_attrs;
    unsigned int l_flags;
    if (!PyArg_ParseTuple(PySequence_Fast_GET_ITEM(seq, i), "SSUIO", &l_trace, &l_span, &l_state,
                          &l_flags, &l_attrs)) {
      Py_DECREF(seq);
      return nullptr;
    }
    tr::Span::Link link;
    if (!Id(l_trace, 16, link.mutable_trace_id()) || !Id(l_span, 8, link.mutable_span_id())) {
      continue;  // a link to nothing
    }
    link.set_trace_state(nsolid::py::OtlpString(l_state));
    link.set_flags(l_flags);
    nsolid::py::ToAttributes(l_attrs, link.mutable_attributes());
    *span.add_links() = std::move(link);
  }
  Py_DECREF(seq);

  if (status_code >= 0 && status_code <= 2) {
    span.mutable_status()->set_code(static_cast<tr::Status::StatusCode>(status_code));
    span.mutable_status()->set_message(nsolid::py::OtlpString(status_message));
  }
  std::string scope_name = nsolid::py::OtlpString(scope);
  std::string version = nsolid::py::OtlpString(scope_version);
  std::lock_guard<std::mutex> lock(S().mu);
  if (!S().agent) Py_RETURN_FALSE;
  S().agent->AddSpan(scope_name, version, std::move(span));
  Py_RETURN_TRUE;
}

PyObject* AgentId(PyObject*, PyObject*) {
  WarnIfOrphaned();
  std::lock_guard<std::mutex> lock(S().mu);
  if (!S().agent) Py_RETURN_NONE;
  return PyUnicode_FromString(S().agent->id().c_str());
}

PyObject* Mark(PyObject*, PyObject* name) {
  if (!PyUnicode_Check(name)) {
    PyErr_SetString(PyExc_TypeError, "a mark's name is a string");
    return nullptr;
  }
  S().bridge.Mark(Utf8(name));
  Py_RETURN_NONE;
}

PyObject* HooksInfo(PyObject*, PyObject*) {
  const auto& h = nsolid::py::FindHooks();
  return Py_BuildValue("{s:O,s:O}", "present", h.present ? Py_True : Py_False, "enabled",
                       h.enabled ? Py_True : Py_False);
}

// For the conformance tests: every thread's stack as the CPU profiler reads
// it, {native id: [(qualname, filename, line), ...]}, innermost first.
PyObject* SampleStacks(PyObject*, PyObject*) {
  std::string error;
  if (!nsolid::py::InitSampler(&error)) {
    PyErr_SetString(PyExc_RuntimeError, error.c_str());
    return nullptr;
  }
  auto sampler = nsolid::py::NewSampler(0, &error);
  std::vector<nsolid::StackSampler::Thread> threads;
  if (!sampler || !sampler->Threads(&threads)) {
    PyErr_SetString(PyExc_RuntimeError, sampler ? "the threads can't be read" : error.c_str());
    return nullptr;
  }
  PyObject* out = PyDict_New();
  std::vector<nsolid::StackFrame> frames;
  for (const auto& t : threads) {
    frames.clear();
    if (!sampler->Stack(t.handle, &frames)) continue;
    PyObject* list = PyList_New(0);
    for (const auto& f : frames) {
      const auto& fn = sampler->Function(f.function);
      PyObject* item = Py_BuildValue("(s#s#i)", fn.name.data(), (Py_ssize_t)fn.name.size(),
                                     fn.file.data(), (Py_ssize_t)fn.file.size(), f.line);
      if (item == nullptr) PyErr_Clear();
      else PyList_Append(list, item);
      Py_XDECREF(item);
    }
    PyObject* key = PyLong_FromUnsignedLongLong(t.native_id);
    PyDict_SetItem(out, key, list);
    Py_DECREF(key);
    Py_DECREF(list);
  }
  return out;
}

// The NodeSource build calls this before importing site, when -X nsolid or
// an NSOLID_* variable enables the agent.
PyObject* InterpreterStart(PyObject*, PyObject*) {
  PyObject* bootstrap = PyImport_ImportModule("nsolid._bootstrap");
  if (bootstrap == nullptr) return nullptr;
  PyObject* r = PyObject_CallMethod(bootstrap, "start_from_interpreter", nullptr);
  Py_DECREF(bootstrap);
  return r;
}

// A METH_FASTCALL function, as the PyCFunction a PyMethodDef holds: through
// void (*)(), or GCC's -Wcast-function-type warns.
PyCFunction Fastcall(PyObject* (*f)(PyObject*, PyObject* const*, Py_ssize_t)) {
  return reinterpret_cast<PyCFunction>(reinterpret_cast<void (*)()>(f));
}

PyMethodDef methods[] = {
    {"start", Start, METH_VARARGS,
     "start(config, runtime, provider) -> agent id\n\nStarts the agent once; later calls "
     "return the running agent's id."},
    {"stop", Stop, METH_NOARGS, "Stops the agent without an exit event."},
    {"patch", PatchConfig, METH_O, "Applies a JSON merge patch to the configuration."},
    {"config", GetConfig, METH_NOARGS, "The configuration, or None when stopped."},
    {"status", Status, METH_NOARGS, "The connection and its counters, or None when stopped."},
    {"agent_id", AgentId, METH_NOARGS, "The agent's id, or None when stopped."},
    {"log", Log, METH_VARARGS,
     "log(scope, time_ns, observed_ns, severity, severity_text, body, attributes, trace_id, "
     "span_id, flags) -> bool\n\nQueues an OTLP log record for the Console."},
    {"span", SpanFn, METH_VARARGS,
     "span(scope, scope_version, trace_id, span_id, parent_span_id, trace_state, flags, name, "
     "kind, start_ns, end_ns, attributes, events, links, status_code, status_message, "
     "dropped_attributes, dropped_events, dropped_links) -> bool\n\nQueues an OTLP span."},
    {"trace_rate", TraceRate, METH_NOARGS,
     "The share of traces to send: traceSampleRate with tracingEnabled, else 0."},
    {"mark", Mark, METH_O, "Records when a start-up phase began."},
    {"hooks", HooksInfo, METH_NOARGS, "What the NodeSource CPython build provides."},
    {"set_exit_error", reinterpret_cast<PyCFunction>(reinterpret_cast<void (*)()>(SetExitError)),
     METH_VARARGS | METH_KEYWORDS,
     "Records the uncaught exception or signal the process will exit with."},
    {"_atexit", AtExit, METH_NOARGS, "Sends the exit event and stops the agent."},
    {"_start", InterpreterStart, METH_NOARGS, "Starts the agent from the interpreter's hook."},
    {"_before_fork", BeforeFork, METH_NOARGS, "Stops the agent's threads and gRPC's."},
    {"_after_fork_parent", AfterForkParent, METH_NOARGS,
     "Restarts the agent with its id; returns it."},
    {"_after_fork_child", AfterForkChild, METH_NOARGS,
     "Starts a new agent with a new id; returns it."},
    {"_heap_census", nsolid::py::HeapCensus, METH_NOARGS,
     "Live objects by type: (rows, tracked, untracked), rows of (type, count, size)."},
    {"_heap_snapshot", Fastcall(nsolid::py::HeapSnapshotBytes), METH_FASTCALL,
     "The heap snapshot (redacted, namer) as .heapsnapshot JSON bytes."},
    {"_heap_sampling_start", Fastcall(nsolid::py::HeapSamplingStart), METH_FASTCALL,
     "Starts heap sampling (interval, depth): None, or why it can't."},
    {"_heap_sampling_stop", nsolid::py::HeapSamplingStop, METH_NOARGS,
     "Stops heap sampling: (nodes, samples, replaced)."},
    {"_heap_sampling_abort", nsolid::py::HeapSamplingAbort, METH_NOARGS,
     "Stops heap sampling, if it runs, for nothing."},
    {"_sample_stacks", SampleStacks, METH_NOARGS,
     "Every thread's stack as the CPU profiler reads it, for tests."},
    {"_loop_codes", Fastcall(nsolid::py::LoopCodes), METH_FASTCALL,
     "_loop_codes(run, selects, main_ident): what nsolid._loops times."},
    {"_loop_enable", nsolid::py::LoopEnable, METH_O,
     "Switches asyncio's timing on or off, with the events."},
    {"_loop_start", Fastcall(nsolid::py::LoopStart), METH_FASTCALL,
     "sys.monitoring's PY_START callback for asyncio."},
    {"_loop_return", Fastcall(nsolid::py::LoopReturn), METH_FASTCALL,
     "sys.monitoring's PY_RETURN callback for asyncio."},
    {"_loop_unwind", Fastcall(nsolid::py::LoopUnwind), METH_FASTCALL,
     "sys.monitoring's PY_UNWIND callback for asyncio."},
    {nullptr, nullptr, 0, nullptr},
};

// The version the agent was built as: the wheel's, or the version of the
// agent a NodeSource CPython build bundles, which has no package metadata.
int Exec(PyObject* m) { return PyModule_AddStringConstant(m, "__version__", NSOLID_AGENT_VERSION); }

PyModuleDef_Slot slots[] = {
    {Py_mod_exec, reinterpret_cast<void*>(Exec)},
    // The agent is per process: only the main interpreter may load it.
    {Py_mod_multiple_interpreters, Py_MOD_MULTIPLE_INTERPRETERS_NOT_SUPPORTED},
#ifdef Py_GIL_DISABLED
    // Loading it leaves a free-threaded build's GIL off.
    {Py_mod_gil, Py_MOD_GIL_NOT_USED},
#endif
    {0, nullptr},
};

PyModuleDef module_def = {
    PyModuleDef_HEAD_INIT, "_nsolid", "The native half of N|Solid's agent for Python.", 0,
    methods, slots, nullptr, nullptr, nullptr,
};

}  // namespace

extern "C" __attribute__((visibility("default"))) PyObject* PyInit__nsolid(void) {
  // The module's own hold on gRPC, so that BeforeFork() can wait for gRPC
  // to shut down; never released otherwise.
  static std::once_flag once;
  std::call_once(once, [] {
    grpc_init();
    pthread_atfork(nullptr, nullptr, ChildAfterRawFork);
  });
  return PyModuleDef_Init(&module_def);
}
