#include "py/loop.h"

#include <algorithm>
#include <atomic>

#include "core/process.h"

namespace nsolid::py {

namespace {

// Threads that ran a loop at once. A thread past these isn't timed.
constexpr int kSlots = 64;
constexpr int kMaxSelects = 8;

// One thread's loop. Its thread writes it, with the GIL; T1 reads it
// without. A thread that ends gives its slot back.
struct Slot {
  std::atomic<uint64_t> native_id{0};  // 0: free
  std::atomic<uint64_t> tstate{0};
  std::atomic<bool> main{false};
  // Callbacks started on this slot, by any thread that held it: T1 tells
  // one callback from the next by it.
  std::atomic<uint64_t> serial{0};
  std::atomic<uint64_t> started_ns{0};  // the running callback's start; 0: none
  std::atomic<int> depth{0};            // Handle._run within Handle._run
  // The callback T1 reported as blocked, and once it ended, how long it ran.
  std::atomic<uint64_t> reported{0};
  std::atomic<uint64_t> unblocked_ns{0};
  std::atomic<uint64_t> unblocked_serial{0};
  // Time in select() outside callbacks, and how many times.
  std::atomic<uint64_t> idle_ns{0};
  std::atomic<uint64_t> iterations{0};
  std::atomic<uint64_t> select_ns{0};  // the select() under way's start; 0: none
};

Slot slots[kSlots];
std::atomic<int> used{0};  // T1 reads the slots below this
std::atomic<bool> enabled{false};

// Strong references, set once with the GIL, and never dropped: the
// callbacks compare against them on every call.
PyObject* run_code = nullptr;
PyObject* select_codes[kMaxSelects] = {};
int selects = 0;
unsigned long main_ident = 0;

// The calling thread's slot, -1 before it ran a callback, -2 if none was free.
thread_local int my_slot = -1;

void End(Slot& s, uint64_t now) {
  s.depth.store(0, std::memory_order_relaxed);
  uint64_t started = s.started_ns.exchange(0);
  if (started == 0) return;
  uint64_t serial = s.serial.load();
  // T1 reported it while it ran (MarkLoopReported() says why this order
  // can't miss it): the end goes to T1 the same way.
  if (s.reported.load() == serial) {
    s.unblocked_ns.store(std::max<uint64_t>(now > started ? now - started : 0, 1));
    s.unblocked_serial.store(serial);
  }
}

// Gives the slot back when its thread ends, ending a callback under way.
struct Releaser {
  int slot = -1;
  ~Releaser() {
    if (slot < 0) return;
    Slot& s = slots[slot];
    End(s, MonotonicNs());
    s.select_ns.store(0);
    s.tstate.store(0);
    s.main.store(false);
    s.native_id.store(0);
  }
};
thread_local Releaser releaser;

Slot* Mine() {
  int i = my_slot;
  if (i >= 0) return &slots[i];
  if (i == -2) return nullptr;
  uint64_t id = PyThread_get_thread_native_id();
  if (id == 0) id = 1;  // only "free" is 0
  for (i = 0; i < kSlots; i++) {
    uint64_t free = 0;
    if (!slots[i].native_id.compare_exchange_strong(free, id)) continue;
    Slot& s = slots[i];
    s.tstate.store(reinterpret_cast<uintptr_t>(PyThreadState_Get()));
    s.main.store(PyThread_get_thread_ident() == main_ident);
    s.depth.store(0, std::memory_order_relaxed);
    s.idle_ns.store(0);
    s.iterations.store(0);
    s.select_ns.store(0);
    int u = used.load();
    while (u < i + 1 && !used.compare_exchange_weak(u, i + 1)) {
    }
    my_slot = i;
    releaser.slot = i;
    return &s;
  }
  my_slot = -2;
  return nullptr;
}

bool IsSelect(PyObject* code) {
  for (int i = 0; i < selects; i++)
    if (select_codes[i] == code) return true;
  return false;
}

// A callback's or a select()'s end, by return or by exception. PY_UNWIND
// brings every function's here, so the code comes first: a few compares,
// before the flag and the thread-local slot, which can cost a call.
void Leave(PyObject* code) {
  bool run = code == run_code;
  if (!run && !IsSelect(code)) return;
  if (!enabled.load(std::memory_order_relaxed)) return;
  int i = my_slot;
  if (i < 0) return;
  Slot& s = slots[i];
  if (run) {
    int d = s.depth.load(std::memory_order_relaxed);
    if (d <= 0) return;  // started before the events were on
    s.depth.store(d - 1, std::memory_order_relaxed);
    if (d == 1) End(s, MonotonicNs());
  } else {
    uint64_t started = s.select_ns.load();
    if (started == 0) return;
    uint64_t now = MonotonicNs();
    s.idle_ns.fetch_add(now > started ? now - started : 0);
    s.select_ns.store(0);
  }
}

}  // namespace

PyObject* LoopCodes(PyObject*, PyObject* const* args, Py_ssize_t nargs) {
  if (nargs != 3 || !PyCode_Check(args[0]) || !PyTuple_Check(args[1]) || !PyLong_Check(args[2])) {
    PyErr_SetString(PyExc_TypeError, "_loop_codes(run, selects, main_ident)");
    return nullptr;
  }
  if (run_code != nullptr) Py_RETURN_NONE;  // once per process
  Py_ssize_t n = PyTuple_GET_SIZE(args[1]);
  for (Py_ssize_t i = 0; i < n && selects < kMaxSelects; i++) {
    PyObject* c = PyTuple_GET_ITEM(args[1], i);
    if (!PyCode_Check(c)) continue;
    select_codes[selects++] = Py_NewRef(c);
  }
  main_ident = PyLong_AsUnsignedLong(args[2]);
  if (PyErr_Occurred()) return nullptr;
  run_code = Py_NewRef(args[0]);
  Py_RETURN_NONE;
}

PyObject* LoopEnable(PyObject*, PyObject* on) {
  int v = PyObject_IsTrue(on);
  if (v < 0) return nullptr;
  // With the GIL, which every slot's thread holds while it writes: none is
  // in a callback of ours now. Those under way end here, as their ends
  // may not come through.
  uint64_t now = MonotonicNs();
  for (int i = 0; i < used.load(); i++) {
    End(slots[i], now);
    slots[i].select_ns.store(0);
  }
  enabled.store(v != 0);
  Py_RETURN_NONE;
}

PyObject* LoopStart(PyObject*, PyObject* const* args, Py_ssize_t nargs) {
  if (nargs < 1 || !enabled.load(std::memory_order_relaxed)) Py_RETURN_NONE;
  PyObject* code = args[0];
  if (code == run_code) {
    Slot* s = Mine();
    if (s == nullptr) Py_RETURN_NONE;
    int d = s->depth.load(std::memory_order_relaxed);
    s->depth.store(d + 1, std::memory_order_relaxed);
    if (d == 0) {
      // serial first: T1 reads started_ns between two reads of it.
      s->serial.fetch_add(1);
      s->started_ns.store(MonotonicNs());
    }
  } else if (IsSelect(code)) {
    // The loop's own select(), outside callbacks, on a thread that ran one:
    // not a select() a callback or another thread makes for itself.
    int i = my_slot;
    if (i < 0) Py_RETURN_NONE;
    Slot& s = slots[i];
    if (s.depth.load(std::memory_order_relaxed) != 0) Py_RETURN_NONE;
    s.iterations.fetch_add(1);
    s.select_ns.store(MonotonicNs());
  }
  Py_RETURN_NONE;
}

PyObject* LoopReturn(PyObject*, PyObject* const* args, Py_ssize_t nargs) {
  if (nargs >= 1) Leave(args[0]);
  Py_RETURN_NONE;
}

// Every function's unwind comes here: Leave() returns after a few compares
// for those not ours.
PyObject* LoopUnwind(PyObject*, PyObject* const* args, Py_ssize_t nargs) {
  if (nargs >= 1) Leave(args[0]);
  Py_RETURN_NONE;
}

void ReadLoops(std::vector<LoopThread>* out) {
  if (!enabled.load()) return;
  int n = used.load();
  for (int i = 0; i < n; i++) {
    Slot& s = slots[i];
    uint64_t id = s.native_id.load();
    if (id == 0) continue;
    // started_ns between two reads of serial: both from the same callback.
    LoopThread t;
    t.slot = i;
    t.serial = s.serial.load();
    t.started_ns = s.started_ns.load();
    if (s.serial.load() != t.serial) t.started_ns = 0;
    t.native_id = id;
    t.handle = s.tstate.load();
    t.main = s.main.load();
    out->push_back(t);
  }
}

// T1 stores reported, then reads started_ns; the callback's thread zeroes
// started_ns, then reads reported (End()). One of them sees the other's
// write: if T1 finds the callback still running, its end sees the report.
bool MarkLoopReported(int slot, uint64_t serial) {
  if (slot < 0 || slot >= kSlots) return false;
  Slot& s = slots[slot];
  s.reported.store(serial);
  return s.serial.load() == serial && s.started_ns.load() != 0;
}

uint64_t TakeLoopUnblocked(int slot, uint64_t serial) {
  if (slot < 0 || slot >= kSlots) return 0;
  Slot& s = slots[slot];
  if (s.unblocked_serial.load() != serial) return 0;
  return s.unblocked_ns.load();
}

void ReadLoopTotals(LoopSample* out) {
  if (!enabled.load()) return;
  int n = used.load();
  for (int i = 0; i < n; i++) {
    Slot& s = slots[i];
    if (s.native_id.load() == 0 || !s.main.load()) continue;
    // With the select() under way, read between two reads of its start.
    for (int tries = 0; tries < 4; tries++) {
      uint64_t a = s.select_ns.load();
      uint64_t idle = s.idle_ns.load();
      uint64_t iterations = s.iterations.load();
      if (s.select_ns.load() != a) continue;
      uint64_t now = MonotonicNs();
      out->present = true;
      out->idle_ns = idle + (a != 0 && now > a ? now - a : 0);
      out->iterations = iterations;
      return;
    }
    return;
  }
}

void ResetLoopsAfterFork() {
  int mine = my_slot;
  for (int i = 0; i < used.load(); i++) {
    Slot& s = slots[i];
    if (i == mine) continue;
    s.started_ns.store(0);
    s.select_ns.store(0);
    s.depth.store(0, std::memory_order_relaxed);
    s.tstate.store(0);
    s.main.store(false);
    s.native_id.store(0);
  }
  // The forking thread is the child's main thread, and a new process: the
  // agent that reported anything is gone.
  main_ident = PyThread_get_thread_ident();
  if (mine >= 0) {
    Slot& s = slots[mine];
    uint64_t id = PyThread_get_thread_native_id();
    s.native_id.store(id == 0 ? 1 : id);
    s.main.store(true);
    s.reported.store(0);
    s.unblocked_serial.store(0);
    s.idle_ns.store(0);
    s.iterations.store(0);
  }
}

}  // namespace nsolid::py
