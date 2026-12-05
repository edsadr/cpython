/* Reading this process's own memory without trusting it.
 *
 * The CPU profiler walks the interpreter's stacks from its own thread,
 * without the GIL, while Python threads change them. A frame or code object
 * can be freed between two reads, so a plain pointer dereference could
 * crash the process. These reads fail instead: on Linux through
 * process_vm_readv() on our own pid, or pread() on /proc/self/mem where a
 * seccomp policy refuses the system call; on macOS through
 * mach_vm_read_overwrite(), for development only.
 */
#ifndef NSOLID_SELFREAD_H
#define NSOLID_SELFREAD_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  uintptr_t addr;
  void* buf;
  size_t len;
} nsolid_read;

/* Copies len bytes at addr into buf. 0, or -1 if any of them can't be read. */
int nsolid_selfread(uintptr_t addr, void* buf, size_t len);

/* Several reads in as few system calls as possible. 0 if every one was read
 * whole, else -1. */
int nsolid_selfreadv(const nsolid_read* reads, size_t n);

/* The most reads one system call makes. Small, because the crash handler
 * reads on whatever alternate signal stack its thread has, which may be
 * faulthandler's: about 12 KiB with musl, and the kernel's frame for the
 * signal takes some of that. Callers batch their reads by it too. */
#define NSOLID_READ_BATCH 32

/* How reads are made: "process_vm_readv", "/proc/self/mem",
 * "mach_vm_read_overwrite", or "none" when neither works. */
const char* nsolid_selfread_method(void);

#ifdef __cplusplus
}
#endif

#endif
