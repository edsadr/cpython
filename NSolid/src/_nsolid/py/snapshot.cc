#define PY_SSIZE_T_CLEAN
#include <Python.h>

#include "py/snapshot.h"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <functional>
#include <new>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "py/attrs.h"
#include "py/pointers.h"
#include "py/sizer.h"

namespace nsolid::py {

namespace {

// The layout's node and edge types, by their place in meta's lists.
enum NodeType : uint32_t {
  kHiddenNode,
  kArrayNode,
  kStringNode,
  kObjectNode,
  kCodeNode,
  kClosureNode,
  kRegexpNode,
  kNumberNode,
  kNativeNode,
  kSyntheticNode,
};

enum EdgeType : uint32_t {
  kContext,
  kElement,
  kProperty,
  kInternal,
  kHidden,
  kShortcut,
  kWeak,
};

constexpr char kMeta[] =
    R"({"snapshot":{"meta":{"node_fields":["type","name","id","self_size","edge_count","detachedness"],)"
    R"("node_types":[["hidden","array","string","object","code","closure","regexp","number","native",)"
    R"("synthetic","concatenated string","sliced string","symbol","bigint","object shape"],)"
    R"("string","number","number","number","number"],)"
    R"("edge_fields":["type","name_or_index","to_node"],)"
    R"("edge_types":[["context","element","property","internal","hidden","shortcut","weak"],)"
    R"("string_or_number","node"],)"
    R"("trace_function_info_fields":["function_id","name","script_name","script_id","line","column"],)"
    R"("trace_node_fields":["id","function_info_index","count","size","children"],)"
    R"("sample_fields":["timestamp_us","last_assigned_id"],)"
    R"("location_fields":["object_index","script_id","line","column"]},)";
constexpr int kNodeFields = 6;

// An edge's type and its name (a string's index) or index, in 32 bits.
constexpr uint32_t kTypeShift = 29;
constexpr uint32_t kMaxName = (1u << kTypeShift) - 1;

// Names are cut to 1,024 characters, as V8 cuts them.
constexpr size_t kMaxNameChars = 1024;

// PyMemberDef's object types: T_OBJECT (6, NULL reads as None) and
// Py_T_OBJECT_EX.
constexpr int kTObject = 6;

// The synthetic nodes, first.
constexpr uint32_t kRoot = 0;
constexpr uint32_t kModules = 1;
constexpr uint32_t kOtherRoots = 2;
constexpr uint32_t kFirstObject = 3;

void AppendCodePoint(Py_UCS4 c, std::string* out) {
  switch (c) {
    case '"':
      out->append("\\\"");
      return;
    case '\\':
      out->append("\\\\");
      return;
    case '\n':
      out->append("\\n");
      return;
    case '\r':
      out->append("\\r");
      return;
    case '\t':
      out->append("\\t");
      return;
    default:
      break;
  }
  if (c < 0x20 || (c >= 0xD800 && c <= 0xDFFF)) {
    // Control characters, and the lone surrogates a str can hold, which have
    // no UTF-8: JSON escapes.
    static const char hex[] = "0123456789abcdef";
    const char e[] = {'\\', 'u', hex[(c >> 12) & 0xF], hex[(c >> 8) & 0xF], hex[(c >> 4) & 0xF],
                      hex[c & 0xF]};
    out->append(e, sizeof e);
  } else if (c < 0x80) {
    out->push_back(static_cast<char>(c));
  } else if (c < 0x800) {
    out->push_back(static_cast<char>(0xC0 | (c >> 6)));
    out->push_back(static_cast<char>(0x80 | (c & 0x3F)));
  } else if (c < 0x10000) {
    out->push_back(static_cast<char>(0xE0 | (c >> 12)));
    out->push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | (c & 0x3F)));
  } else {
    out->push_back(static_cast<char>(0xF0 | (c >> 18)));
    out->push_back(static_cast<char>(0x80 | ((c >> 12) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | (c & 0x3F)));
  }
}

// A str's text as JSON string content, without quotes, cut to the first
// kMaxNameChars characters. Reads it in place: allocates no Python object.
std::string Escape(PyObject* s) {
  std::string out;
  const int kind = PyUnicode_KIND(s);
  const void* data = PyUnicode_DATA(s);
  Py_ssize_t n = PyUnicode_GET_LENGTH(s);
  if (static_cast<size_t>(n) > kMaxNameChars) n = kMaxNameChars;
  for (Py_ssize_t i = 0; i < n; i++) AppendCodePoint(PyUnicode_READ(kind, data, i), &out);
  return out;
}

// A C string the interpreter names something with (UTF-8), the same way.
std::string Escape(const char* s) {
  std::string out;
  for (; *s != '\0'; s++) {
    const unsigned char c = static_cast<unsigned char>(*s);
    if (c >= 0x80) out.push_back(static_cast<char>(c));  // UTF-8 as it is
    else AppendCodePoint(c, &out);
  }
  return out;
}

// The strings table: each once, in the order first used.
class Strings {
 public:
  // Throws std::bad_alloc.
  uint32_t Intern(std::string s) {
    auto [it, added] = index_.try_emplace(std::move(s), static_cast<uint32_t>(order_.size()));
    if (added) {
      if (order_.size() >= kMaxName) throw std::bad_alloc();
      order_.push_back(&it->first);
    }
    return it->second;
  }

  void Write(std::string* out) const {
    for (size_t i = 0; i < order_.size(); i++) {
      if (i > 0) out->append(",\n");
      out->push_back('"');
      out->append(*order_[i]);
      out->push_back('"');
    }
  }

 private:
  std::unordered_map<std::string, uint32_t> index_;
  std::vector<const std::string*> order_;  // the map keeps its keys where they are
};

struct Edge {
  PyObject* to;  // after the walk, the target's node index
  uint32_t from;
  uint32_t name;  // EdgeType << kTypeShift | a string's index, or an index
};

struct Member {
  uint32_t name;
  Py_ssize_t offset;
};

// What the walk keeps: a reference to every node, so that none goes away,
// or has its memory reused, before it is named and sized.
struct Walk {
  bool redacted = false;
  PyObject* modules = nullptr;  // sys.modules, borrowed
  std::vector<PyObject*> nodes;  // by index; the synthetic ones null
  std::vector<Edge> edges;
  PointerSet seen;  // untracked nodes
  std::vector<uint32_t> pending;  // untracked nodes still to expand
  Strings strings;
  // Interned str to its string's index, while the walk runs and nothing
  // can free them.
  std::unordered_map<PyObject*, uint32_t> names;
  std::unordered_map<PyTypeObject*, std::vector<Member>> members;
  std::unordered_map<PyTypeObject*, uint32_t> key_names;
  // The object being expanded, the targets of its named edges, sorted
  // before its traverse function runs, and the count of its hidden edges.
  uint32_t from = 0;
  std::vector<PyObject*> named;
  uint32_t hidden = 0;
  bool out_of_memory = false;

  uint32_t s_class, s_dict, s_redacted, s_referent, s_self, s_cell, s_code, s_defaults,
      s_kwdefaults, s_name, s_qualname, s_annotations, s_bases;
};

// Makes o a node if the collector's walk won't show it. Throws std::bad_alloc.
void Reach(Walk* w, PyObject* o) {
  if (PyObject_GC_IsTracked(o)) return;  // the walk shows it
  if (!w->seen.Insert(o)) return;
  w->nodes.push_back(o);
  Py_INCREF(o);
  w->pending.push_back(static_cast<uint32_t>(w->nodes.size() - 1));
}

void Add(Walk* w, EdgeType type, uint32_t name, PyObject* to) {
  if (to == nullptr) return;
  w->edges.push_back({to, w->from, (static_cast<uint32_t>(type) << kTypeShift) | name});
  Reach(w, to);
}

// An edge whose reference the traverse function shows too: it isn't
// repeated as a hidden one.
void Named(Walk* w, EdgeType type, uint32_t name, PyObject* to) {
  if (to == nullptr) return;
  Add(w, type, name, to);
  w->named.push_back(to);
}

void Element(Walk* w, size_t i, PyObject* to, bool named) {
  if (i <= kMaxName) {
    Add(w, kElement, static_cast<uint32_t>(i), to);
  } else {
    char digits[24];
    auto [end, ec] = std::to_chars(digits, digits + sizeof digits, i);
    Add(w, kInternal, w->strings.Intern(std::string(digits, end)), to);
  }
  if (named && to != nullptr) w->named.push_back(to);
}

// A str's string index, as an edge's name.
uint32_t Name(Walk* w, PyObject* s, bool redact) {
  const bool interned = PyUnicode_CHECK_INTERNED(s) != 0;
  if (redact && !interned) return w->s_redacted;
  if (interned) {
    auto it = w->names.find(s);
    if (it != w->names.end()) return it->second;
  }
  const uint32_t i = w->strings.Intern(Escape(s));
  if (interned) w->names.emplace(s, i);
  return i;
}

// A dict's entries: str keys name property edges, small ints element edges;
// other keys "[type]" internal ones. Each key gets a hidden edge.
void DictEntries(Walk* w, PyObject* o, bool named) {
  const bool modules = o == w->modules;
  const bool redact = w->redacted && !modules;  // module names are no data
  Py_ssize_t pos = 0;
  PyObject* key;
  PyObject* value;
  uint32_t k = 0;
  while (PyDict_Next(o, &pos, &key, &value)) {  // borrowed; allocates nothing
    if (PyUnicode_Check(key)) {
      const uint32_t name = Name(w, key, redact);
      Add(w, kProperty, name, value);
      if (modules && value != Py_None) {
        w->edges.push_back({value, kModules, (kProperty << kTypeShift) | name});
      }
    } else if (PyLong_CheckExact(key) &&
               PyUnstable_Long_IsCompact(reinterpret_cast<PyLongObject*>(key)) &&
               PyUnstable_Long_CompactValue(reinterpret_cast<PyLongObject*>(key)) >= 0) {
      Element(w, static_cast<size_t>(
                     PyUnstable_Long_CompactValue(reinterpret_cast<PyLongObject*>(key))),
              value, false);
    } else {
      PyTypeObject* t = Py_TYPE(key);
      auto [it, added] = w->key_names.try_emplace(t, 0);
      if (added) it->second = w->strings.Intern("[" + Escape(t->tp_name) + "]");
      Add(w, kInternal, it->second, value);
    }
    Add(w, kHidden, k++ & kMaxName, key);
    if (named) {
      w->named.push_back(value);
      w->named.push_back(key);
    }
  }
}

void Items(Walk* w, PyObject* o, bool named) {
  const bool list = PyList_Check(o);
  const Py_ssize_t n = list ? PyList_GET_SIZE(o) : PyTuple_GET_SIZE(o);
  PyObject** items = list ? reinterpret_cast<PyListObject*>(o)->ob_item
                          : reinterpret_cast<PyTupleObject*>(o)->ob_item;
  for (Py_ssize_t i = 0; i < n; i++) Element(w, static_cast<size_t>(i), items[i], named);
}

// A type's object members, its bases' included: __slots__, and the fields
// C types name. Throws std::bad_alloc.
const std::vector<Member>& MembersOf(Walk* w, PyTypeObject* t) {
  auto [it, added] = w->members.try_emplace(t);
  if (!added) return it->second;
  std::vector<Member> found;
  for (PyTypeObject* b = t; b != nullptr; b = b->tp_base) {
    for (PyMemberDef* m = b->tp_members; m != nullptr && m->name != nullptr; m++) {
      if (m->type != kTObject && m->type != Py_T_OBJECT_EX) continue;
      if (m->flags & Py_RELATIVE_OFFSET) continue;
      bool known = false;
      for (const Member& f : found) known = known || f.offset == m->offset;
      if (!known) found.push_back({w->strings.Intern(Escape(m->name)), m->offset});
    }
  }
  it->second = std::move(found);
  return it->second;
}

PyObject* Slot(PyObject* o, Py_ssize_t offset) {
  return *reinterpret_cast<PyObject**>(reinterpret_cast<char*>(o) + offset);
}

int InlineAttr(PyObject* name, PyObject* value, void* arg) {
  auto* w = static_cast<Walk*>(arg);
  try {
    Named(w, kProperty, Name(w, name, w->redacted), value);
  } catch (const std::bad_alloc&) {
    w->out_of_memory = true;
    return 1;
  }
  return 0;
}

// tp_traverse's visitor: what has no name yet becomes a hidden edge.
int Unnamed(PyObject* o, void* arg) {
  auto* w = static_cast<Walk*>(arg);
  if (o == nullptr ||
      std::binary_search(w->named.begin(), w->named.end(), o, std::less<PyObject*>())) {
    return 0;
  }
  try {
    Add(w, kHidden, w->hidden++ & kMaxName, o);
  } catch (const std::bad_alloc&) {
    w->out_of_memory = true;
    return 1;  // stops the traverse
  }
  return 0;
}

// Node `from`'s edges. Runs nothing of the application's and allocates no
// Python object, so it can run inside the collector's walk. Throws
// std::bad_alloc.
void Expand(Walk* w, PyObject* o, uint32_t from) {
  w->from = from;
  w->hidden = 0;
  w->named.clear();
  PyTypeObject* t = Py_TYPE(o);
  Named(w, kInternal, w->s_class, reinterpret_cast<PyObject*>(t));
  // What these show is all their traverse functions show.
  if (t == &PyDict_Type) return DictEntries(w, o, false);
  if (t == &PyList_Type || t == &PyTuple_Type) return Items(w, o, false);

  if (PyDict_Check(o)) DictEntries(w, o, true);
  else if (PyList_Check(o) || PyTuple_Check(o)) Items(w, o, true);
  const std::vector<Member>& members = MembersOf(w, t);
  for (const Member& m : members) Named(w, kProperty, m.name, Slot(o, m.offset));
  if (t->tp_dictoffset > 0) {
    bool member = false;
    for (const Member& m : members) member = member || m.offset == t->tp_dictoffset;
    if (!member) Named(w, kProperty, w->s_dict, Slot(o, t->tp_dictoffset));
  } else {
    Named(w, kProperty, w->s_dict, nsolid_managed_dict(o));
  }
  nsolid_inline_attrs(o, InlineAttr, w);
  if (w->out_of_memory) throw std::bad_alloc();

  if (PyFunction_Check(o)) {
    auto* f = reinterpret_cast<PyFunctionObject*>(o);
    Named(w, kProperty, w->s_code, f->func_code);
    Named(w, kProperty, w->s_defaults, f->func_defaults);
    Named(w, kProperty, w->s_kwdefaults, f->func_kwdefaults);
    Named(w, kProperty, w->s_name, f->func_name);
    Named(w, kProperty, w->s_qualname, f->func_qualname);
    Named(w, kProperty, w->s_annotations, f->func_annotations);
  } else if (PyType_Check(o)) {
    auto* type = reinterpret_cast<PyTypeObject*>(o);
    // Static builtin types keep theirs in the interpreter. A borrowed
    // reference's worth: the type or the interpreter holds it.
    PyObject* dict = PyType_GetDict(type);
    Py_XDECREF(dict);
    Named(w, kProperty, w->s_dict, dict);
    Named(w, kProperty, w->s_bases, type->tp_bases);
    if (type->tp_flags & Py_TPFLAGS_HEAPTYPE) {
      auto* heap = reinterpret_cast<PyHeapTypeObject*>(o);
      Named(w, kProperty, w->s_name, heap->ht_name);
      Named(w, kProperty, w->s_qualname, heap->ht_qualname);
    }
  } else if (PyCell_Check(o)) {
    Named(w, kProperty, w->s_cell, PyCell_GET(o));
  } else if (PyCFunction_Check(o)) {
    Named(w, kProperty, w->s_self, reinterpret_cast<PyCFunctionObject*>(o)->m_self);
  } else if (PyWeakref_CheckRef(o)) {
    // Holds nothing: a node already, or no edge.
    PyObject* referent = reinterpret_cast<PyWeakReference*>(o)->wr_object;
    if (referent != nullptr && referent != Py_None) {
      w->edges.push_back({referent, from, (kWeak << kTypeShift) | w->s_referent});
    }
  }

  if (t->tp_traverse != nullptr && PyObject_IS_GC(o)) {
    std::sort(w->named.begin(), w->named.end(), std::less<PyObject*>());
    t->tp_traverse(o, Unnamed, w);
    if (w->out_of_memory) throw std::bad_alloc();
  }
}

// PyUnstable_GC_VisitObjects' callback: 0 stops the walk.
int Visit(PyObject* o, void* arg) {
  auto* w = static_cast<Walk*>(arg);
  try {
    if (!PyObject_GC_IsTracked(o)) {
      Reach(w, o);  // a free-threaded build shows untracked objects too
    } else {
      w->nodes.push_back(o);
      Py_INCREF(o);
      Expand(w, o, static_cast<uint32_t>(w->nodes.size() - 1));
    }
    while (!w->pending.empty()) {
      const uint32_t i = w->pending.back();
      w->pending.pop_back();
      Expand(w, w->nodes[i], i);
    }
  } catch (const std::bad_alloc&) {
    w->out_of_memory = true;
  }
  return w->out_of_memory ? 0 : 1;
}

// Edges by node, in the order the walk added them.
struct Graph {
  std::vector<uint32_t> first;  // node i's edges are [first[i], first[i + 1])
  std::vector<uint32_t> to;
  std::vector<uint32_t> name;
  std::vector<uint32_t> others;  // "(other roots)"'s
};

// Resolves the edges' targets to nodes, dropping those to objects that
// aren't any (the collector's permanent generation, a weakref's referent
// that nothing else holds), and groups them by node. Throws std::bad_alloc.
void Build(Walk* w, Graph* g) {
  const size_t n = w->nodes.size();
  {
    PointerIndex index(n);
    for (size_t i = kFirstObject; i < n; i++) index.Add(w->nodes[i], static_cast<uint32_t>(i));
    g->first.assign(n + 1, 0);
    for (Edge& e : w->edges) {
      const uint32_t to = index.Find(e.to);
      e.to = reinterpret_cast<PyObject*>(static_cast<uintptr_t>(to));
      if (to != PointerIndex::kNone) g->first[e.from + 1]++;
    }
  }
  for (size_t i = 0; i < n; i++) g->first[i + 1] += g->first[i];
  g->to.resize(g->first[n]);
  g->name.resize(g->first[n]);
  std::vector<uint32_t> next(g->first.begin(), g->first.end() - 1);
  for (const Edge& e : w->edges) {
    const uint32_t to = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(e.to));
    if (to == PointerIndex::kNone) continue;
    const uint32_t at = next[e.from]++;
    g->to[at] = to;
    g->name[at] = e.name;
  }
  std::vector<Edge>().swap(w->edges);
}

// "(other roots)": nodes nothing reaches from the modules, those nothing
// refers to first, then one of each cycle left. Throws std::bad_alloc.
void FindOtherRoots(Graph* g) {
  const size_t n = g->first.size() - 1;
  std::vector<uint32_t> referrers(n, 0);
  for (size_t e = 0; e < g->to.size(); e++) {
    if ((g->name[e] >> kTypeShift) != kWeak) referrers[g->to[e]]++;
  }
  std::vector<bool> reached(n, false);
  std::vector<uint32_t> queue;
  auto spread = [&](uint32_t start) {
    reached[start] = true;
    queue.push_back(start);
    while (!queue.empty()) {
      const uint32_t i = queue.back();
      queue.pop_back();
      for (uint32_t e = g->first[i]; e < g->first[i + 1]; e++) {
        const uint32_t to = g->to[e];
        if (!reached[to] && (g->name[e] >> kTypeShift) != kWeak) {
          reached[to] = true;
          queue.push_back(to);
        }
      }
    }
  };
  reached[kRoot] = reached[kOtherRoots] = true;
  spread(kModules);
  for (uint32_t pass = 0; pass < 2; pass++) {
    for (uint32_t i = kFirstObject; i < n; i++) {
      if (reached[i] || (pass == 0 && referrers[i] != 0)) continue;
      g->others.push_back(i);
      spread(i);
    }
  }
}

void AppendNumber(uint64_t v, std::string* out) {
  char digits[24];
  auto [end, ec] = std::to_chars(digits, digits + sizeof digits, v);
  out->append(digits, end);
}

void AppendEdge(uint32_t type, uint32_t name, uint32_t to, std::string* out) {
  AppendNumber(type, out);
  out->push_back(',');
  AppendNumber(name, out);
  out->push_back(',');
  AppendNumber(static_cast<uint64_t>(to) * kNodeFields, out);
}

// Names, sizes and writes the nodes; false with an error set.
bool WriteNodes(Walk* w, const Graph& g, PyObject* namer, std::string* out) {
  Sizer sizer;
  std::unordered_map<PyTypeObject*, uint32_t> type_names;
  const size_t n = w->nodes.size();
  for (size_t i = 0; i < n; i++) {
    uint32_t type = kObjectNode;
    uint32_t name;
    uint64_t size = 0;
    uint32_t edges = g.first[i + 1] - g.first[i];
    PyObject* o = w->nodes[i];
    if (i == kRoot) {
      type = kSyntheticNode;
      name = w->strings.Intern("");
      edges = 2;
    } else if (i == kModules) {
      type = kSyntheticNode;
      name = w->strings.Intern("(modules)");
    } else if (i == kOtherRoots) {
      type = kSyntheticNode;
      name = w->strings.Intern("(other roots)");
      edges = static_cast<uint32_t>(g.others.size());
    } else if (PyUnicode_CheckExact(o)) {
      type = kStringNode;
      name = w->redacted ? w->s_redacted : w->strings.Intern(Escape(o));
    } else if (PyFunction_Check(o) &&
               PyUnicode_Check(reinterpret_cast<PyFunctionObject*>(o)->func_qualname)) {
      type = kClosureNode;
      name = w->strings.Intern(Escape(reinterpret_cast<PyFunctionObject*>(o)->func_qualname));
    } else if (PyCFunction_Check(o)) {
      type = kClosureNode;
      name = w->strings.Intern(Escape(reinterpret_cast<PyCFunctionObject*>(o)->m_ml->ml_name));
    } else if (PyCode_Check(o)) {
      type = kCodeNode;
      name = w->strings.Intern(Escape(reinterpret_cast<PyCodeObject*>(o)->co_qualname));
    } else {
      if (PyLong_CheckExact(o) || PyBool_Check(o) || PyFloat_CheckExact(o) ||
          PyComplex_CheckExact(o)) {
        type = kNumberNode;
      }
      PyTypeObject* t = Py_TYPE(o);
      auto [it, added] = type_names.try_emplace(t, 0);
      if (added) {
        PyObject* s = PyObject_CallOneArg(namer, reinterpret_cast<PyObject*>(t));
        if (s == nullptr) return false;
        if (!PyUnicode_Check(s)) {
          Py_DECREF(s);
          PyErr_SetString(PyExc_TypeError, "the namer returns str");
          return false;
        }
        it->second = w->strings.Intern(Escape(s));
        Py_DECREF(s);
      }
      name = it->second;
    }
    if (o != nullptr) size = sizer.Size(o);
    if (i > 0) out->push_back('\n');
    AppendNumber(type, out);
    out->push_back(',');
    AppendNumber(name, out);
    out->push_back(',');
    AppendNumber(static_cast<uint64_t>(i) * 2 + 1, out);  // odd, as V8's
    out->push_back(',');
    AppendNumber(size, out);
    out->push_back(',');
    AppendNumber(edges, out);
    out->append(",0,");
  }
  if (n > 0) out->pop_back();  // the last comma
  return true;
}

void WriteEdges(const Graph& g, std::string* out) {
  AppendEdge(kElement, 1, kModules, out);
  out->push_back(',');
  AppendEdge(kElement, 2, kOtherRoots, out);
  auto write = [&](uint32_t e) {
    out->append(",\n");
    AppendEdge(g.name[e] >> kTypeShift, g.name[e] & kMaxName, g.to[e], out);
  };
  for (uint32_t e = g.first[kModules]; e < g.first[kModules + 1]; e++) write(e);
  for (size_t k = 0; k < g.others.size(); k++) {
    out->append(",\n");
    AppendEdge(kElement, static_cast<uint32_t>(k + 1), g.others[k], out);
  }
  const size_t n = g.first.size() - 1;
  for (uint32_t e = g.first[kFirstObject]; e < g.first[n]; e++) write(e);
}

bool Write(Walk* w, PyObject* namer, std::string* out) {
  Graph g;
  Build(w, &g);
  FindOtherRoots(&g);
  const size_t n = w->nodes.size();
  const size_t edges = 2 + g.first[n] - g.first[kFirstObject] + g.first[kModules + 1] -
                       g.first[kModules] + g.others.size();
  out->reserve(n * 24 + edges * 12);
  out->append(kMeta);
  out->append("\"node_count\":");
  AppendNumber(n, out);
  out->append(",\"edge_count\":");
  AppendNumber(edges, out);
  out->append(",\"trace_function_count\":0,\"extra_native_bytes\":0},\n\"nodes\":[");
  if (!WriteNodes(w, g, namer, out)) return false;
  out->append("],\n\"edges\":[");
  WriteEdges(g, out);
  out->append(
      "],\n\"trace_function_infos\":[],\n\"trace_tree\":[],\n\"samples\":[],\n"
      "\"locations\":[],\n\"strings\":[");
  w->strings.Write(out);
  out->append("]}\n");
  return true;
}

void Common(Walk* w) {
  w->s_class = w->strings.Intern("__class__");
  w->s_dict = w->strings.Intern("__dict__");
  w->s_redacted = w->strings.Intern("(redacted)");
  w->s_referent = w->strings.Intern("referent");
  w->s_self = w->strings.Intern("__self__");
  w->s_cell = w->strings.Intern("cell_contents");
  w->s_code = w->strings.Intern("__code__");
  w->s_defaults = w->strings.Intern("__defaults__");
  w->s_kwdefaults = w->strings.Intern("__kwdefaults__");
  w->s_name = w->strings.Intern("__name__");
  w->s_qualname = w->strings.Intern("__qualname__");
  w->s_annotations = w->strings.Intern("__annotations__");
  w->s_bases = w->strings.Intern("__bases__");
}

}  // namespace

bool HeapSnapshot(bool redacted, PyObject* namer, std::string* out) {
  Walk walk;
  walk.redacted = redacted;
  walk.modules = PyImport_GetModuleDict();
  bool ok = false;
  try {
    Common(&walk);
    walk.nodes.assign(kFirstObject, nullptr);
  } catch (const std::bad_alloc&) {
    PyErr_NoMemory();
    return false;
  }
  PyUnstable_GC_VisitObjects(Visit, &walk);
  walk.pending.clear();
  walk.seen = PointerSet();
  walk.names.clear();
  // Naming calls namer, and sizing allocates: a collection then would run
  // finalizers, which are the application's code, in the middle of it.
  const int collecting = PyGC_Disable();
  if (walk.out_of_memory) {
    PyErr_NoMemory();
  } else {
    try {
      ok = Write(&walk, namer, out);
    } catch (const std::bad_alloc&) {
      PyErr_NoMemory();
    }
  }
  if (!ok) std::string().swap(*out);
  for (PyObject* o : walk.nodes) Py_XDECREF(o);
  if (collecting) PyGC_Enable();
  return ok;
}

PyObject* HeapSnapshotBytes(PyObject*, PyObject* const* args, Py_ssize_t nargs) {
  if (nargs != 2) {
    PyErr_SetString(PyExc_TypeError, "_heap_snapshot(redacted, namer)");
    return nullptr;
  }
  const int redacted = PyObject_IsTrue(args[0]);
  if (redacted < 0) return nullptr;
  std::string json;
  if (!HeapSnapshot(redacted != 0, args[1], &json)) return nullptr;
  return PyBytes_FromStringAndSize(json.data(), static_cast<Py_ssize_t>(json.size()));
}

}  // namespace nsolid::py
