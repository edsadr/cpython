/* Walking the interpreter's stacks from a thread with no Python thread
 * state, for the CPU profiler.
 *
 * unwind.c is compiled against the internal headers of the CPython it is
 * built for, so every struct offset comes from the compiler; a wheel is
 * built per minor version. On 3.13 and later, init also checks those offsets
 * against the ones the running interpreter publishes for debuggers
 * (_Py_DebugOffsets), and refuses a mismatch. Every read goes through
 * selfread.h, so a frame freed under the walk fails the read instead of
 * crashing.
 *
 * Nothing here includes Python.h: the C++ side uses these as plain data.
 */
#ifndef NSOLID_UNWIND_H
#define NSOLID_UNWIND_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  uint64_t tstate;     /* the PyThreadState, as a handle */
  uint64_t native_id;  /* the OS thread id (threading.get_native_id()) */
  uint64_t thread_id;  /* threading.get_ident() */
  int main;            /* the interpreter's main thread */
} nsolid_pythread;

typedef struct {
  uint64_t code;      /* the code object */
  uint64_t qualname;  /* str */
  uint64_t filename;  /* str */
  uint64_t linetable; /* bytes, in the location table format */
  int32_t firstlineno;
  int32_t addrq; /* the instruction, in code units; -1 if unknown */
} nsolid_pyframe;

/* The main interpreter's GIL, as one read of it finds it. */
typedef struct {
  int locked;
  /* Another thread waited for the GIL past its switch interval and asked the
   * holder to let it go. */
  int requested;
  /* Bumped each time another thread takes the GIL. */
  uint64_t switches;
  uint64_t holder; /* the last holder's PyThreadState, as a handle */
} nsolid_gil;

/* With the GIL, on any thread of the main interpreter. 0, or -1 with the
 * reason in err. */
int nsolid_unwind_init(char* err, size_t err_len);

/* The rest without the GIL, from any thread, once init succeeded. */

/* The main interpreter's threads: how many were written, or -1. */
int nsolid_unwind_threads(nsolid_pythread* out, int max);

/* Scratch memory nsolid_unwind_stack() needs for max frames. */
size_t nsolid_unwind_scratch_size(int max);

/* A thread's Python frames, innermost first: how many were written, or -1
 * if the stack couldn't be read whole (it changed under the walk). Past max
 * frames the outermost ones are left out. */
int nsolid_unwind_stack(uint64_t tstate, nsolid_pyframe* out, int max, void* scratch);

/* The GIL's state: 0, or -1 if it can't be read. */
int nsolid_unwind_gil(nsolid_gil* out);

/* In a free-threaded build: 1 while the main interpreter's GIL is on, 0
 * while it is off. -1 in a build with a GIL. Needs no init. */
int nsolid_gil_enabled(void);

/* A thread's native id (threading.get_native_id()), or 0 if it can't be
 * read. */
uint64_t nsolid_unwind_native_id(uint64_t tstate);

/* The calling thread's Python frames, innermost first: their code objects,
 * at most max. With the GIL (its thread state attached), so the stack can't
 * change under the walk: it is read in place, not through selfread.h, and
 * needs no init. For the heap sampler's allocator hook, which can afford no
 * system call and must allocate nothing. 0 if the thread has no thread state
 * or no frame, or runs in a subinterpreter; -1 on a free-threaded 3.13. */
int nsolid_unwind_own(uint64_t* codes, int max);

/* A str as UTF-8: its length, or -1. At most len bytes are written; the
 * length is the whole string's. */
int64_t nsolid_unwind_str(uint64_t str, char* buf, size_t len);

/* A bytes object's contents, as nsolid_unwind_str(). */
int64_t nsolid_unwind_bytes(uint64_t bytes, char* buf, size_t len);

#ifdef __cplusplus
}
#endif

#endif
