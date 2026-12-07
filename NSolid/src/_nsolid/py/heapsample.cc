// See heapsample.h.
#include "py/heapsample.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "py/unwind.h"

namespace nsolid::py {
namespace {

constexpr int kMaxDepth = 128;
// The free path's filter: a counter per slot, of the live samples whose
// pointers hash there. 256 Ki slots keep a false hit under 1% up to about
// 2,500 live samples, a 1.25 GB heap at the default interval.
constexpr int kFilterBits = 18;
constexpr size_t kFilterSlots = size_t{1} << kFilterBits;

// One domain's hook, as installed: what it wraps. Never freed, since a
// thread may be inside it.
struct Hook {
  PyMemAllocatorEx next;
};

constexpr PyMemAllocatorDomain kDomains[3] = {PYMEM_DOMAIN_RAW, PYMEM_DOMAIN_MEM,
                                              PYMEM_DOMAIN_OBJ};
// Each domain's latest hook. The hooks find theirs here, not through ctx:
// they are installed with the ctx of the allocator they wrap, so swapping
// them changes only function pointers. Other threads call the allocators
// while they are swapped, a field at a time, and so can't pair a function
// with another's ctx.
std::atomic<Hook*> g_hook[3];
// Whether a domain's chain still holds the hook: on top, or under an
// allocator something else put over it. With a thread state.
bool g_installed[3] = {false, false, false};

std::atomic<bool> g_active{false};
// Bumped at each start, so each thread draws a new countdown.
std::atomic<uint64_t> g_generation{0};
std::atomic<int64_t> g_interval{512 * 1024};
std::atomic<int> g_depth{16};
std::atomic<uint8_t> g_filter[kFilterSlots];  // written under g_mu

struct Tls {
  uint64_t generation = 0;
  int64_t remaining = 0;  // bytes to the next sample
  uint64_t rng = 0;
  // Hook calls in progress on this thread: the object domain's allocator
  // calls the raw one for large blocks, and that call is the same block.
  int nested = 0;
};
thread_local Tls tls;

struct Live {
  uint32_t node;
  uint64_t size;
  uint64_t ordinal;
};

struct Node {
  uint32_t parent;
  PyObject* code;  // null: no Python frame
};

struct ChildKey {
  uint32_t parent;
  PyObject* code;
  bool operator==(const ChildKey& o) const { return parent == o.parent && code == o.code; }
};

struct ChildHash {
  size_t operator()(const ChildKey& k) const {
    return std::hash<uintptr_t>()(reinterpret_cast<uintptr_t>(k.code)) * 31u + k.parent;
  }
};

struct Session {
  std::vector<Node> nodes{Node{0, nullptr}};  // the root first
  std::unordered_map<ChildKey, uint32_t, ChildHash> children;
  std::unordered_map<uintptr_t, Live> live;
  std::unordered_set<PyObject*> codes;  // each one holds a reference
  uint64_t ordinal = 0;
  int64_t interval = 0;
};

std::mutex g_mu;
Session* g_session = nullptr;  // under g_mu

inline size_t Slot(const void* p) {
  uint64_t x = (reinterpret_cast<uintptr_t>(p) >> 4) * 0x9E3779B97F4A7C15ull;
  return static_cast<size_t>(x >> (64 - kFilterBits));
}

// Under g_mu. A counter that reached 255 stays there.
void FilterAdd(size_t slot) {
  uint8_t c = g_filter[slot].load(std::memory_order_relaxed);
  if (c < 255) g_filter[slot].store(c + 1, std::memory_order_relaxed);
}

void FilterRemove(size_t slot) {
  uint8_t c = g_filter[slot].load(std::memory_order_relaxed);
  if (c > 0 && c < 255) g_filter[slot].store(c - 1, std::memory_order_relaxed);
}

uint64_t Random(Tls& t) {  // xorshift64*
  if (t.rng == 0) {
    t.rng = static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()) ^
            reinterpret_cast<uintptr_t>(&t);
    if (t.rng == 0) t.rng = 0x9E3779B97F4A7C15ull;
  }
  t.rng ^= t.rng >> 12;
  t.rng ^= t.rng << 25;
  t.rng ^= t.rng >> 27;
  return t.rng * 0x2545F4914F6CDD1Dull;
}

// Bytes to the next sample: exponential, of mean interval, so sampling each
// byte is a Poisson process.
int64_t NextInterval(Tls& t) {
  const double mean = static_cast<double>(g_interval.load(std::memory_order_relaxed));
  const double u = static_cast<double>((Random(t) >> 11) + 1) * 0x1.0p-53;  // (0, 1]
  const double v = -std::log(u) * mean;
  if (v < 1) return 1;
  if (v > 1e15) return static_cast<int64_t>(1e15);
  return static_cast<int64_t>(v);
}

// Under g_mu, with a thread state when code isn't null.
uint32_t Child(Session* s, uint32_t parent, PyObject* code) {
  auto [it, added] = s->children.try_emplace(ChildKey{parent, code}, 0);
  if (added) {
    it->second = static_cast<uint32_t>(s->nodes.size());
    s->nodes.push_back(Node{parent, code});
    if (code != nullptr && s->codes.insert(code).second) Py_INCREF(code);
  }
  return it->second;
}

void Record(void* p, size_t size) {
  uint64_t codes[kMaxDepth];
  // Only a thread with its thread state attached has frames to read, and
  // then the frames keep their code objects alive: they can be kept. Free-
  // threaded builds too: the thread reads its own frames, and an increment
  // from any attached thread is safe.
  int n = nsolid_unwind_own(codes, g_depth.load(std::memory_order_relaxed));
  if (n < 0) n = 0;
  std::lock_guard<std::mutex> lock(g_mu);
  Session* s = g_session;
  if (s == nullptr) return;
  try {
    uint32_t node = 0;
    if (n == 0) node = Child(s, 0, nullptr);
    for (int i = n - 1; i >= 0; i--) node = Child(s, node, reinterpret_cast<PyObject*>(codes[i]));
    const auto key = reinterpret_cast<uintptr_t>(p);
    auto [it, added] = s->live.try_emplace(key, Live{node, size, s->ordinal});
    s->ordinal++;
    if (added) {
      FilterAdd(Slot(p));
    } else {  // a block freed where the hook didn't see it
      it->second = Live{node, size, s->ordinal - 1};
    }
  } catch (...) {
    // Out of memory: the sample is lost, the allocation isn't.
  }
}

void Allocated(Tls& t, void* p, size_t size) {
  if (!g_active.load(std::memory_order_relaxed)) return;
  const uint64_t gen = g_generation.load(std::memory_order_relaxed);
  if (t.generation != gen) {
    t.generation = gen;
    t.remaining = NextInterval(t);
  }
  t.remaining -= static_cast<int64_t>(size);
  if (t.remaining > 0) return;
  t.remaining = NextInterval(t);
  Record(p, size);
}

// Forgets a sampled block: true, and what it was, if p was one.
bool Take(void* p, Live* out) {
  if (p == nullptr || !g_active.load(std::memory_order_relaxed)) return false;
  const size_t slot = Slot(p);
  if (g_filter[slot].load(std::memory_order_relaxed) == 0) return false;
  std::lock_guard<std::mutex> lock(g_mu);
  Session* s = g_session;
  if (s == nullptr) return false;
  auto it = s->live.find(reinterpret_cast<uintptr_t>(p));
  if (it == s->live.end()) return false;
  if (out != nullptr) *out = it->second;
  s->live.erase(it);
  FilterRemove(slot);
  return true;
}

// Puts back a block a failed realloc() left as it was.
void Restore(void* p, const Live& l) {
  std::lock_guard<std::mutex> lock(g_mu);
  Session* s = g_session;
  if (s == nullptr) return;
  try {
    if (s->live.try_emplace(reinterpret_cast<uintptr_t>(p), l).second) FilterAdd(Slot(p));
  } catch (...) {
  }
}

// The domain's hook. Spins only in the instant after the first install, if
// this thread sees the hook before the store that preceded it.
template <int D>
Hook* Current() {
  Hook* h;
  while ((h = g_hook[D].load(std::memory_order_acquire)) == nullptr) {
  }
  return h;
}

template <int D>
void* HookMalloc(void*, size_t size) {
  Hook* h = Current<D>();
  Tls& t = tls;
  t.nested++;
  void* p = h->next.malloc(h->next.ctx, size);
  t.nested--;
  if (p != nullptr && t.nested == 0) Allocated(t, p, size);
  return p;
}

template <int D>
void* HookCalloc(void*, size_t nelem, size_t elsize) {
  Hook* h = Current<D>();
  Tls& t = tls;
  t.nested++;
  void* p = h->next.calloc(h->next.ctx, nelem, elsize);
  t.nested--;
  if (p != nullptr && t.nested == 0) Allocated(t, p, nelem * elsize);
  return p;
}

template <int D>
void* HookRealloc(void*, void* ptr, size_t size) {
  Hook* h = Current<D>();
  Tls& t = tls;
  if (t.nested > 0) return h->next.realloc(h->next.ctx, ptr, size);
  // Forgotten before the block can move, so a new block at the same address
  // on another thread can't be forgotten in its place.
  Live old{};
  const bool had = Take(ptr, &old);
  t.nested++;
  void* p = h->next.realloc(h->next.ctx, ptr, size);
  t.nested--;
  if (p == nullptr) {
    if (had) Restore(ptr, old);
    return p;
  }
  Allocated(t, p, size);
  return p;
}

// No nesting guard: a block the object domain frees through the raw one is
// forgotten before, so the raw hook finds nothing. Frees are the commonest
// call, and this keeps them off thread-local storage.
template <int D>
void HookFree(void*, void* ptr) {
  Hook* h = Current<D>();
  Take(ptr, nullptr);
  h->next.free(h->next.ctx, ptr);
}

template <int D>
PyMemAllocatorEx Ours(void* ctx) {
  return {ctx, HookMalloc<D>, HookCalloc<D>, HookRealloc<D>, HookFree<D>};
}

PyMemAllocatorEx OursFor(int i, void* ctx) {
  return i == 0 ? Ours<0>(ctx) : i == 1 ? Ours<1>(ctx) : Ours<2>(ctx);
}

bool IsOurs(int i, const PyMemAllocatorEx& a) {
  return a.malloc == OursFor(i, nullptr).malloc;
}

// With a thread state. A hook still in the chain from an earlier session,
// passing calls through, is kept; elsewhere a new one wraps what is there.
void Install() {
  for (int i = 0; i < 3; i++) {
    if (g_installed[i]) continue;
    PyMemAllocatorEx cur;
    PyMem_GetAllocator(kDomains[i], &cur);
    g_hook[i].store(new Hook{cur}, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    PyMemAllocatorEx ours = OursFor(i, cur.ctx);
    PyMem_SetAllocator(kDomains[i], &ours);
    g_installed[i] = true;
  }
}

// With a thread state. Takes each hook out where it is the domain's allocator.
// One something else holds in its place stays, passing calls through: true
// if there was one.
bool Uninstall() {
  bool replaced = false;
  for (int i = 0; i < 3; i++) {
    if (!g_installed[i]) continue;
    PyMemAllocatorEx cur;
    PyMem_GetAllocator(kDomains[i], &cur);
    if (IsOurs(i, cur)) {
      PyMem_SetAllocator(kDomains[i], &g_hook[i].load(std::memory_order_relaxed)->next);
      g_installed[i] = false;
    } else {
      replaced = true;
    }
  }
  return replaced;
}

// Ends the session: no hook touches it once this returns.
Session* Detach() {
  std::lock_guard<std::mutex> lock(g_mu);
  Session* s = g_session;
  g_session = nullptr;
  g_active.store(false, std::memory_order_relaxed);
  return s;
}

// With a thread state.
void Release(Session* s) {
  for (PyObject* code : s->codes) Py_DECREF(code);
  delete s;
}

// What a sample of size bytes stands for: V8's estimate, the bytes of the
// allocations of that size its sampling would have missed included.
double Scale(uint64_t size, int64_t interval) {
  if (size == 0) return static_cast<double>(interval);
  const double s = static_cast<double>(size);
  return s / (1.0 - std::exp(-s / static_cast<double>(interval)));
}

PyObject* Result(Session* s, bool replaced) {
  std::vector<double> self(s->nodes.size(), 0.0);
  std::vector<std::pair<uint64_t, const Live*>> by_ordinal;
  by_ordinal.reserve(s->live.size());
  for (const auto& [ptr, l] : s->live) by_ordinal.emplace_back(l.ordinal, &l);
  std::sort(by_ordinal.begin(), by_ordinal.end());

  PyObject* samples = PyList_New(static_cast<Py_ssize_t>(by_ordinal.size()));
  if (samples == nullptr) return nullptr;
  Py_ssize_t i = 0;
  for (const auto& [ordinal, l] : by_ordinal) {
    const double est = Scale(l->size, s->interval);
    self[l->node] += est;
    PyObject* row = Py_BuildValue("(KIK)", static_cast<unsigned long long>(std::llround(est)),
                                  l->node, static_cast<unsigned long long>(ordinal));
    if (row == nullptr) {
      Py_DECREF(samples);
      return nullptr;
    }
    PyList_SET_ITEM(samples, i++, row);
  }

  PyObject* nodes = PyList_New(static_cast<Py_ssize_t>(s->nodes.size()));
  if (nodes == nullptr) {
    Py_DECREF(samples);
    return nullptr;
  }
  for (size_t k = 0; k < s->nodes.size(); k++) {
    const Node& n = s->nodes[k];
    PyObject* row = Py_BuildValue("(IOK)", n.parent, n.code != nullptr ? n.code : Py_None,
                                  static_cast<unsigned long long>(std::llround(self[k])));
    if (row == nullptr) {
      Py_DECREF(samples);
      Py_DECREF(nodes);
      return nullptr;
    }
    PyList_SET_ITEM(nodes, static_cast<Py_ssize_t>(k), row);
  }
  return Py_BuildValue("(NNO)", nodes, samples, replaced ? Py_True : Py_False);
}

}  // namespace

PyObject* HeapSamplingStart(PyObject*, PyObject* const* args, Py_ssize_t nargs) {
  if (nargs != 2) {
    PyErr_SetString(PyExc_TypeError, "_heap_sampling_start(interval, depth)");
    return nullptr;
  }
  const long long interval = PyLong_AsLongLong(args[0]);
  if (interval == -1 && PyErr_Occurred()) return nullptr;
  const long depth = PyLong_AsLong(args[1]);
  if (depth == -1 && PyErr_Occurred()) return nullptr;
  if (interval < 1 || depth < 1) {
    PyErr_SetString(PyExc_ValueError, "interval and depth are at least 1");
    return nullptr;
  }
  auto* s = new Session;
  s->interval = interval;
  {
    // Claimed first: without a GIL, two threads could start at once. No hook
    // uses the session until g_active is set.
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_session != nullptr) {
      delete s;
      return PyUnicode_FromString("heap sampling is running");
    }
    g_session = s;
  }
  for (auto& slot : g_filter) slot.store(0, std::memory_order_relaxed);
  g_interval.store(interval, std::memory_order_relaxed);
  g_depth.store(static_cast<int>(depth < kMaxDepth ? depth : kMaxDepth),
                std::memory_order_relaxed);
  g_generation.fetch_add(1, std::memory_order_relaxed);
  Install();
  {
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_session == s) g_active.store(true, std::memory_order_relaxed);
  }
  Py_RETURN_NONE;
}

PyObject* HeapSamplingStop(PyObject*, PyObject*) {
  Session* s = Detach();
  if (s == nullptr) {
    PyErr_SetString(PyExc_RuntimeError, "no heap sampling is running");
    return nullptr;
  }
  const bool replaced = Uninstall();
  PyObject* result = Result(s, replaced);
  Release(s);
  return result;
}

PyObject* HeapSamplingAbort(PyObject*, PyObject*) {
  AbortHeapSampling();
  Py_RETURN_NONE;
}

void AbortHeapSampling() {
  Session* s = Detach();
  if (s == nullptr) return;
  Uninstall();
  Release(s);
}

}  // namespace nsolid::py
