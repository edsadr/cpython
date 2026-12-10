/* See unwind.h. The internal headers give the layouts of the interpreter,
 * thread, frame and code structs for the CPython this file is compiled for. */
#define Py_BUILD_CORE_MODULE 1
#include <Python.h>

#include "internal/pycore_ceval.h"
#include "internal/pycore_frame.h"
#include "internal/pycore_interp.h"
#include "internal/pycore_runtime.h"
#if PY_VERSION_HEX >= 0x030E0000
#include "internal/pycore_stackref.h"
#endif

#include <stdio.h>
#include <string.h>

#include "py/selfread.h"
#include "py/unwind.h"

#if PY_VERSION_HEX < 0x030C0000
#error "N|Solid's agent needs CPython 3.12 or later"
#endif

/* The frame owner that marks an entry frame on the C stack, never shown. */
#if PY_VERSION_HEX >= 0x030E0000
#define OWNED_BY_C FRAME_OWNED_BY_INTERPRETER
#else
#define OWNED_BY_C FRAME_OWNED_BY_CSTACK
#endif

/* A frame's code object and current instruction. 3.12 keeps the last
 * instruction run; later versions the one running or about to. Either way
 * its offset is what the location table is indexed by. */
#if PY_VERSION_HEX >= 0x030E0000
#define FRAME_CODE(f) ((uintptr_t)((f)->f_executable.bits & ~(uintptr_t)Py_TAG_BITS))
#elif PY_VERSION_HEX >= 0x030D0000
#define FRAME_CODE(f) ((uintptr_t)(f)->f_executable)
#else
#define FRAME_CODE(f) ((uintptr_t)(f)->f_code)
#endif
#if PY_VERSION_HEX >= 0x030D0000
#define FRAME_INSTR(f) ((uintptr_t)(f)->instr_ptr)
#else
#define FRAME_INSTR(f) ((uintptr_t)(f)->prev_instr)
#endif

/* A free-threaded build gives each thread its own copy of the bytecode to
 * specialize, from 3.14: a frame's instruction points into its thread's copy,
 * which the frame names by index into the code object's co_tlbc. Index 0 is
 * the copy at the end of the code object, as in a build with a GIL. */
#if defined(Py_GIL_DISABLED) && PY_VERSION_HEX >= 0x030E0000
#define HAVE_TLBC 1
#endif

/* Only the frame's fixed part is read, never its locals. */
#define FRAME_HEADER offsetof(_PyInterpreterFrame, localsplus)
/* A code object up to its bytecode: every field the profiler needs. */
#define CODE_HEADER offsetof(PyCodeObject, co_code_adaptive)
#define CODE_SLOT ((CODE_HEADER + 15) & ~(size_t)15)

static PyInterpreterState* interp;
static unsigned long main_ident;
static uintptr_t gil; /* the main interpreter's struct _gil_runtime_state */
static int ready;

typedef struct {
  uintptr_t code;
  uintptr_t instr;
  uintptr_t start; /* the bytecode instr points into; 0 if unknown */
  int owner;
#ifdef HAVE_TLBC
  int32_t tlbc;
#endif
} raw_frame;

static int Read(uintptr_t addr, void* buf, size_t len) {
  return nsolid_selfread(addr, buf, len);
}

static int Fail(char* err, size_t len, const char* why) {
  if (err != NULL && len > 0) snprintf(err, len, "%s", why);
  return -1;
}

/* The innermost frame of a thread, complete or not. */
static int CurrentFrame(uintptr_t tstate, uintptr_t* frame) {
#if PY_VERSION_HEX >= 0x030D0000
  return Read(tstate + offsetof(PyThreadState, current_frame), frame, sizeof *frame);
#else
  uintptr_t cframe = 0;
  if (Read(tstate + offsetof(PyThreadState, cframe), &cframe, sizeof cframe) != 0) return -1;
  if (cframe == 0) {
    *frame = 0;
    return 0;
  }
  if (Read(cframe + offsetof(_PyCFrame, current_frame), frame, sizeof *frame) != 0) return -1;
  /* Only the thread's root cframe is ever without a frame. Starting,
   * _PyEval_EvalFrameDefault points tstate->cframe at a cframe on its C
   * stack, then sets that cframe's current_frame: in between it holds
   * whatever the stack did, often 0 after a collection. Not an empty
   * stack: this read missed. */
  if (*frame == 0 && cframe != tstate + offsetof(PyThreadState, root_cframe)) return -1;
  return 0;
#endif
}

#if PY_VERSION_HEX >= 0x030D0000
/* The interpreter publishes its own offsets for debuggers. A wheel built for
 * this minor version must agree with every one it uses. */
static int CheckDebugOffsets(char* err, size_t len) {
  const _Py_DebugOffsets* d = &interp->runtime->debug_offsets;
  if (memcmp(d->cookie, "xdebugpy", 8) != 0)
    return Fail(err, len, "the interpreter publishes no debug offsets");
  if ((d->version >> 16) != (PY_VERSION_HEX >> 16))
    return Fail(err, len, "the interpreter is another minor version than this wheel's");
#ifdef Py_GIL_DISABLED
  if (!d->free_threaded) return Fail(err, len, "the interpreter has a GIL and this wheel is free-threaded");
#else
  if (d->free_threaded) return Fail(err, len, "the interpreter is free-threaded and this wheel isn't");
#endif
#define SAME(field, ours) \
  if (d->field != (uint64_t)(ours)) return Fail(err, len, "the interpreter's " #field " differs");
  SAME(interpreter_state.threads_head, offsetof(PyInterpreterState, threads.head));
  SAME(thread_state.next, offsetof(PyThreadState, next));
  SAME(thread_state.current_frame, offsetof(PyThreadState, current_frame));
  SAME(thread_state.thread_id, offsetof(PyThreadState, thread_id));
  SAME(thread_state.native_thread_id, offsetof(PyThreadState, native_thread_id));
  SAME(interpreter_frame.previous, offsetof(_PyInterpreterFrame, previous));
  SAME(interpreter_frame.executable, offsetof(_PyInterpreterFrame, f_executable));
  SAME(interpreter_frame.instr_ptr, offsetof(_PyInterpreterFrame, instr_ptr));
  SAME(interpreter_frame.owner, offsetof(_PyInterpreterFrame, owner));
  SAME(code_object.filename, offsetof(PyCodeObject, co_filename));
  SAME(code_object.qualname, offsetof(PyCodeObject, co_qualname));
  SAME(code_object.linetable, offsetof(PyCodeObject, co_linetable));
  SAME(code_object.firstlineno, offsetof(PyCodeObject, co_firstlineno));
  SAME(code_object.co_code_adaptive, offsetof(PyCodeObject, co_code_adaptive));
  SAME(pyobject.ob_type, offsetof(PyObject, ob_type));
#ifdef HAVE_TLBC
  SAME(interpreter_frame.tlbc_index, offsetof(_PyInterpreterFrame, tlbc_index));
  SAME(code_object.co_tlbc, offsetof(PyCodeObject, co_tlbc));
  SAME(interpreter_state.gil_runtime_state_enabled, offsetof(struct _gil_runtime_state, enabled));
#endif
#undef SAME
  return 0;
}
#endif

/* Unwinds the calling thread and compares with what the interpreter says. */
static int SelfTest(char* err, size_t len) {
  PyThreadState* me = PyThreadState_Get();
  nsolid_pythread threads[256];
  int n = nsolid_unwind_threads(threads, 256);
  if (n < 0) return Fail(err, len, "the thread list can't be read");
  int found = 0;
  for (int i = 0; i < n; i++) {
    if (threads[i].tstate != (uintptr_t)me) continue;
    found = 1;
    if (threads[i].native_id != (uint64_t)PyThread_get_thread_native_id())
      return Fail(err, len, "a thread's native id reads wrong");
  }
  if (!found) return Fail(err, len, "the calling thread isn't in the thread list");

  PyFrameObject* top = PyEval_GetFrame(); /* borrowed */
  if (top == NULL) return 0;
  nsolid_pyframe frames[8];
  static char scratch[8 * (sizeof(raw_frame) + CODE_SLOT) + 16];
  int depth = nsolid_unwind_stack((uintptr_t)me, frames, 8, scratch);
  if (depth <= 0) return Fail(err, len, "the calling thread's stack can't be read");
  PyCodeObject* code = PyFrame_GetCode(top);
  int same = frames[0].code == (uintptr_t)code;
  Py_DECREF(code);
  if (!same) return Fail(err, len, "the calling thread's stack reads wrong");
  return 0;
}

int nsolid_unwind_init(char* err, size_t err_len) {
  /* Again after fork(): the child's main thread is the one that forked. */
  ready = 0;
#if defined(Py_GIL_DISABLED) && !defined(HAVE_TLBC)
  return Fail(err, err_len, "free-threaded builds need CPython 3.14 or later");
#else
  if ((Py_Version >> 16) != (PY_VERSION_HEX >> 16))
    return Fail(err, err_len, "the interpreter is another minor version than this wheel's");
  if (strcmp(nsolid_selfread_method(), "none") == 0)
    return Fail(err, err_len, "this process can't read its own memory");
  interp = PyInterpreterState_Main();
  if (interp == NULL) return Fail(err, err_len, "no main interpreter");
  main_ident = interp->runtime->main_thread;
  gil = (uintptr_t)interp->ceval.gil;
#if PY_VERSION_HEX >= 0x030D0000
  if (CheckDebugOffsets(err, err_len) != 0) return -1;
#endif
  ready = 1;
  if (SelfTest(err, err_len) != 0) {
    ready = 0;
    return -1;
  }
  return 0;
#endif
}

int nsolid_unwind_threads(nsolid_pythread* out, int max) {
  if (!ready) return -1;
  uintptr_t ts = 0;
  if (Read((uintptr_t)interp + offsetof(PyInterpreterState, threads.head), &ts, sizeof ts) != 0)
    return -1;
  int n = 0;
  while (ts != 0 && n < max) {
    PyThreadState t;
    if (Read(ts, &t, sizeof t) != 0) return -1;
    out[n].tstate = ts;
    out[n].native_id = (uint64_t)t.native_thread_id;
    out[n].thread_id = (uint64_t)t.thread_id;
    out[n].main = t.thread_id == main_ident;
    n++;
    ts = (uintptr_t)t.next;
  }
  return n;
}

#ifdef HAVE_TLBC
/* Where each frame's bytecode starts, for frames that run a thread's own
 * copy. A copy that can't be read leaves the frame's line unknown: the array
 * of copies grows, and is replaced, as threads start. */
static void ThreadCopies(raw_frame* raw, int n, const char* codes) {
  nsolid_read reads[NSOLID_READ_BATCH];
  int which[NSOLID_READ_BATCH];
  Py_ssize_t sizes[NSOLID_READ_BATCH];
  int i = 0;
  while (i < n) {
    int k = 0;
    for (; i < n && k < NSOLID_READ_BATCH; i++) {
      if (raw[i].tlbc == 0) continue;
      const PyCodeObject* co = (const PyCodeObject*)(codes + (size_t)i * CODE_SLOT);
      if ((uintptr_t)co->ob_base.ob_base.ob_type != (uintptr_t)&PyCode_Type) continue;
      raw[i].start = 0;
      if (raw[i].tlbc < 0 || co->co_tlbc == NULL) continue;
      reads[k].addr = (uintptr_t)co->co_tlbc;
      reads[k].buf = &sizes[k];
      reads[k].len = sizeof sizes[k];
      which[k++] = i;
    }
    if (k == 0) continue;
    if (nsolid_selfreadv(reads, (size_t)k) != 0) continue;
    int m = 0;
    for (int j = 0; j < k; j++) {
      int f = which[j];
      if (raw[f].tlbc >= sizes[j]) continue;
      const PyCodeObject* co = (const PyCodeObject*)(codes + (size_t)f * CODE_SLOT);
      reads[m].addr = (uintptr_t)co->co_tlbc + offsetof(_PyCodeArray, entries) +
                      (uintptr_t)raw[f].tlbc * sizeof(char*);
      reads[m].buf = &raw[f].start;
      reads[m].len = sizeof raw[f].start;
      which[m++] = f;
    }
    if (m > 0 && nsolid_selfreadv(reads, (size_t)m) != 0)
      for (int j = 0; j < m; j++) raw[which[j]].start = 0;
  }
}
#endif

size_t nsolid_unwind_scratch_size(int max) {
  return (size_t)max * (sizeof(raw_frame) + CODE_SLOT) + 16;
}

int nsolid_unwind_stack(uint64_t tstate, nsolid_pyframe* out, int max, void* scratch) {
  if (!ready || max <= 0) return -1;
  raw_frame* raw = (raw_frame*)scratch;
  char* codes = (char*)(((uintptr_t)(raw + max) + 15) & ~(uintptr_t)15);

  uintptr_t f = 0;
  if (CurrentFrame((uintptr_t)tstate, &f) != 0) return -1;
  int n = 0;
  int c_owned = 1; /* whether the frame last read was an entry frame */
  /* Bounded: a cycle read from memory that changed must not loop. */
  for (int steps = 0; f != 0 && n < max && steps < 4 * max + 64; steps++) {
    union {
      _PyInterpreterFrame frame;
      char bytes[sizeof(_PyInterpreterFrame)];
    } h;
    if (Read(f, &h, FRAME_HEADER) != 0) return -1;
    c_owned = h.frame.owner == OWNED_BY_C;
    if (!c_owned) {
      raw[n].code = FRAME_CODE(&h.frame);
      raw[n].instr = FRAME_INSTR(&h.frame);
      raw[n].owner = h.frame.owner;
#ifdef HAVE_TLBC
      raw[n].tlbc = h.frame.tlbc_index;
#endif
      if (raw[n].code != 0) n++;
    }
    f = (uintptr_t)h.frame.previous;
  }
  /* The thread runs on while this reads it: the walk can start from a stale
   * pointer, step onto a frame popped and reused, or onto a coroutine's frame
   * that has just yielded and so lost its caller. Every thread's chain ends
   * at an entry frame (3.15: the thread's base frame), so one that ends
   * anywhere else was read from memory that changed: this read missed. */
  if (f == 0 && !c_owned) return -1;

  /* The code objects, NSOLID_READ_BATCH to a system call. */
  nsolid_read reads[NSOLID_READ_BATCH];
  for (int at = 0; at < n; at += NSOLID_READ_BATCH) {
    int k = n - at < NSOLID_READ_BATCH ? n - at : NSOLID_READ_BATCH;
    for (int i = 0; i < k; i++) {
      reads[i].addr = raw[at + i].code;
      reads[i].buf = codes + (size_t)(at + i) * CODE_SLOT;
      reads[i].len = CODE_HEADER;
    }
    if (nsolid_selfreadv(reads, (size_t)k) != 0) return -1;
  }

  for (int i = 0; i < n; i++) raw[i].start = raw[i].code + CODE_HEADER;
#ifdef HAVE_TLBC
  ThreadCopies(raw, n, codes);
#endif

  int written = 0;
  for (int i = 0; i < n; i++) {
    const PyCodeObject* co = (const PyCodeObject*)(codes + (size_t)i * CODE_SLOT);
    /* Every frame but an entry frame runs a code object: one that doesn't
     * was read from memory that changed. */
    if ((uintptr_t)co->ob_base.ob_base.ob_type != (uintptr_t)&PyCode_Type) return -1;
    Py_ssize_t units = co->ob_base.ob_size;
    intptr_t addrq = -1;
    if (raw[i].start != 0) {
      addrq = ((intptr_t)raw[i].instr - (intptr_t)raw[i].start) / (intptr_t)sizeof(_Py_CODEUNIT);
      if (addrq < -1 || addrq >= units) continue;
    }
    /* A frame still setting up isn't shown, as in tracebacks. */
    if (raw[i].start != 0 && raw[i].owner != FRAME_OWNED_BY_GENERATOR &&
        addrq < co->_co_firsttraceable)
      continue;
    out[written].code = raw[i].code;
    out[written].qualname = (uintptr_t)co->co_qualname;
    out[written].filename = (uintptr_t)co->co_filename;
    out[written].linetable = (uintptr_t)co->co_linetable;
    out[written].firstlineno = co->co_firstlineno;
    out[written].addrq = addrq < 0 ? -1 : (int32_t)addrq;
    written++;
  }
  return written;
}

int nsolid_unwind_own(uint64_t* codes, int max) {
#if defined(Py_GIL_DISABLED) && !defined(HAVE_TLBC)
  (void)codes;
  (void)max;
  return -1;
#else
#if PY_VERSION_HEX >= 0x030D0000
  PyThreadState* ts = PyThreadState_GetUnchecked();
  _PyInterpreterFrame* f = ts != NULL ? ts->current_frame : NULL;
#else
  PyThreadState* ts = _PyThreadState_UncheckedGet();
  _PyInterpreterFrame* f = ts != NULL && ts->cframe != NULL ? ts->cframe->current_frame : NULL;
#endif
  /* A subinterpreter's code objects are its own: the agent, in the main
   * interpreter, keeps none of them. */
  if (ts == NULL || ts->interp != PyInterpreterState_Main()) return 0;
  int n = 0;
  for (; f != NULL && n < max; f = f->previous) {
    if (f->owner == OWNED_BY_C) continue;
    uintptr_t code = FRAME_CODE(f);
    if (code == 0 || Py_TYPE((PyObject*)code) != &PyCode_Type) continue;
    const PyCodeObject* co = (const PyCodeObject*)code;
    uintptr_t start = code + CODE_HEADER;
#ifdef HAVE_TLBC
    /* The thread is attached, so the array it reads can't be freed under it. */
    const _PyCodeArray* copies = (const _PyCodeArray*)_Py_atomic_load_ptr_acquire(&co->co_tlbc);
    if (f->tlbc_index != 0) {
      if (copies == NULL || f->tlbc_index < 0 || f->tlbc_index >= copies->size) continue;
      start = (uintptr_t)copies->entries[f->tlbc_index];
    }
#endif
    /* A frame still setting up isn't shown, as in tracebacks. */
    intptr_t addrq =
        ((intptr_t)FRAME_INSTR(f) - (intptr_t)start) / (intptr_t)sizeof(_Py_CODEUNIT);
    if (f->owner != FRAME_OWNED_BY_GENERATOR && addrq < co->_co_firsttraceable) continue;
    codes[n++] = code;
  }
  return n;
#endif
}

int nsolid_unwind_gil(nsolid_gil* out) {
  if (!ready || gil == 0) return -1;
  struct _gil_runtime_state g;
  if (Read(gil, &g, sizeof g) != 0) return -1;
#if PY_VERSION_HEX >= 0x030D0000
  out->locked = g.locked > 0;
  out->holder = (uintptr_t)g.last_holder;
#else
  out->locked = g.locked._value > 0;
  out->holder = (uintptr_t)g.last_holder._value;
#endif
  out->switches = (uint64_t)g.switch_number;
  out->requested = 0;
#if PY_VERSION_HEX >= 0x030D0000
  /* A waiting thread asks on the holder's own eval breaker. */
  if (out->holder != 0) {
    uintptr_t breaker = 0;
    if (Read(out->holder + offsetof(PyThreadState, eval_breaker), &breaker, sizeof breaker) != 0)
      return -1;
    out->requested = (breaker & _PY_GIL_DROP_REQUEST_BIT) != 0;
  }
#else
  /* The interpreter's, in 3.12. */
  int request = 0;
  if (Read((uintptr_t)interp + offsetof(PyInterpreterState, ceval.gil_drop_request), &request,
           sizeof request) != 0)
    return -1;
  out->requested = request != 0;
#endif
  return 0;
}

int nsolid_gil_enabled(void) {
#ifdef Py_GIL_DISABLED
  PyInterpreterState* main = PyInterpreterState_Main();
  if (main == NULL || main->ceval.gil == NULL) return -1;
  return _Py_atomic_load_int_relaxed(&main->ceval.gil->enabled) != 0;
#else
  return -1;
#endif
}

uint64_t nsolid_unwind_native_id(uint64_t tstate) {
  if (!ready || tstate == 0) return 0;
  unsigned long id = 0;
  if (Read((uintptr_t)tstate + offsetof(PyThreadState, native_thread_id), &id, sizeof id) != 0)
    return 0;
  return (uint64_t)id;
}

/* UTF-8 for one code point; the buffer has room for 4 bytes. */
static size_t Utf8(uint32_t c, char* o) {
  if (c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF)) c = 0xFFFD; /* not a character */
  if (c < 0x80) {
    o[0] = (char)c;
    return 1;
  }
  if (c < 0x800) {
    o[0] = (char)(0xC0 | (c >> 6));
    o[1] = (char)(0x80 | (c & 0x3F));
    return 2;
  }
  if (c < 0x10000) {
    o[0] = (char)(0xE0 | (c >> 12));
    o[1] = (char)(0x80 | ((c >> 6) & 0x3F));
    o[2] = (char)(0x80 | (c & 0x3F));
    return 3;
  }
  o[0] = (char)(0xF0 | (c >> 18));
  o[1] = (char)(0x80 | ((c >> 12) & 0x3F));
  o[2] = (char)(0x80 | ((c >> 6) & 0x3F));
  o[3] = (char)(0x80 | (c & 0x3F));
  return 4;
}

/* Names and paths longer than this are cut. */
#define MAX_CHARS 4096

int64_t nsolid_unwind_str(uint64_t str, char* buf, size_t len) {
  if (!ready || str == 0) return -1;
  PyCompactUnicodeObject h;
  if (Read((uintptr_t)str, &h, sizeof(PyASCIIObject)) != 0) return -1;
  const PyASCIIObject* a = &h._base;
  if ((uintptr_t)a->ob_base.ob_type != (uintptr_t)&PyUnicode_Type) return -1;
  if (!a->state.compact || a->length < 0) return -1;
  Py_ssize_t chars = a->length < MAX_CHARS ? a->length : MAX_CHARS;
  if (a->state.ascii) {
    size_t n = (size_t)chars < len ? (size_t)chars : len;
    if (Read((uintptr_t)str + sizeof(PyASCIIObject), buf, n) != 0) return -1;
    return chars;
  }
  if (Read((uintptr_t)str, &h, sizeof h) != 0) return -1;
  int kind = a->state.kind;
  if (kind != 1 && kind != 2 && kind != 4) return -1;
  /* A chunk at a time, to keep the stack small for the crash handler
   * (NSOLID_READ_BATCH). Aligned for every kind. */
  uint32_t units[128];
  const Py_ssize_t per = (Py_ssize_t)(sizeof units / sizeof units[0]);
  const uintptr_t data = (uintptr_t)str + sizeof(PyCompactUnicodeObject);
  size_t out = 0;
  for (Py_ssize_t at = 0; at < chars; at += per) {
    Py_ssize_t k = chars - at < per ? chars - at : per;
    if (Read(data + (uintptr_t)at * (uintptr_t)kind, units, (size_t)k * (size_t)kind) != 0)
      return -1;
    for (Py_ssize_t i = 0; i < k; i++) {
      uint32_t c;
      if (kind == 1)
        c = ((const uint8_t*)units)[i];
      else if (kind == 2)
        c = ((const uint16_t*)units)[i];
      else
        c = units[i];
      char enc[4];
      size_t n = Utf8(c, enc);
      for (size_t j = 0; j < n; j++, out++)
        if (out < len) buf[out] = enc[j];
    }
  }
  return (int64_t)out;
}

/* Location tables longer than this are cut: a line past it reads unknown. */
#define MAX_BYTES (1 << 20)

int64_t nsolid_unwind_bytes(uint64_t bytes, char* buf, size_t len) {
  if (!ready || bytes == 0) return -1;
  PyBytesObject h;
  if (Read((uintptr_t)bytes, &h, offsetof(PyBytesObject, ob_sval)) != 0) return -1;
  if ((uintptr_t)h.ob_base.ob_base.ob_type != (uintptr_t)&PyBytes_Type) return -1;
  Py_ssize_t size = h.ob_base.ob_size;
  if (size < 0) return -1;
  if (size > MAX_BYTES) size = MAX_BYTES;
  size_t n = (size_t)size < len ? (size_t)size : len;
  if (Read((uintptr_t)bytes + offsetof(PyBytesObject, ob_sval), buf, n) != 0) return -1;
  return size;
}
