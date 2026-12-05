#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "py/selfread.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/mach_vm.h>
#else
#include <fcntl.h>
#include <limits.h>
#include <sys/uio.h>
#endif

#if defined(__APPLE__)

int nsolid_selfread(uintptr_t addr, void* buf, size_t len) {
  if (len == 0) return 0;
  mach_vm_size_t got = 0;
  kern_return_t kr = mach_vm_read_overwrite(mach_task_self(), (mach_vm_address_t)addr,
                                            (mach_vm_size_t)len, (mach_vm_address_t)buf, &got);
  return kr == KERN_SUCCESS && got == len ? 0 : -1;
}

int nsolid_selfreadv(const nsolid_read* reads, size_t n) {
  for (size_t i = 0; i < n; i++)
    if (nsolid_selfread(reads[i].addr, reads[i].buf, reads[i].len) != 0) return -1;
  return 0;
}

const char* nsolid_selfread_method(void) { return "mach_vm_read_overwrite"; }

#else

#ifndef IOV_MAX
#define IOV_MAX 1024
#endif

enum { kUnknown, kVmReadv, kProcMem, kNone };

/* Read by every caller, written when a method is chosen or refused. */
static _Atomic int method = kUnknown;
static int mem_fd = -1;
static pid_t mem_pid = 0;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;

/* /proc/self/mem, opened by this process: a descriptor inherited across
 * fork() still reads the parent. With mu held. */
static int MemFd(void) {
  pid_t pid = getpid();
  if (mem_fd >= 0 && mem_pid == pid) return mem_fd;
  if (mem_fd >= 0) close(mem_fd);
  mem_fd = open("/proc/self/mem", O_RDONLY | O_CLOEXEC);
  mem_pid = pid;
  return mem_fd;
}

static int ProcMemRead(uintptr_t addr, void* buf, size_t len) {
  pthread_mutex_lock(&mu);
  int fd = MemFd();
  pthread_mutex_unlock(&mu);
  if (fd < 0) return -1;
  size_t done = 0;
  while (done < len) {
    ssize_t r = pread(fd, (char*)buf + done, len - done, (off_t)(addr + done));
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) return -1;
    done += (size_t)r;
  }
  return 0;
}

/* One batch of at most NSOLID_READ_BATCH reads. 0, -1 when memory is
 * unreadable, or -2 when the system call itself is refused. */
static int VmReadv(const nsolid_read* reads, size_t n) {
  struct iovec local[NSOLID_READ_BATCH];
  struct iovec remote[NSOLID_READ_BATCH];
  size_t total = 0;
  for (size_t i = 0; i < n; i++) {
    local[i].iov_base = reads[i].buf;
    local[i].iov_len = reads[i].len;
    remote[i].iov_base = (void*)reads[i].addr;
    remote[i].iov_len = reads[i].len;
    total += reads[i].len;
  }
  ssize_t r;
  do {
    r = process_vm_readv(getpid(), local, n, remote, n, 0);
  } while (r < 0 && errno == EINTR);
  if (r < 0) return errno == ENOSYS || errno == EPERM ? -2 : -1;
  /* A read across an unmapped page stops there: short means failed. */
  return (size_t)r == total ? 0 : -1;
}

static void Choose(void) {
  if (method != kUnknown) return;
  /* Read something that is surely mapped: a local variable. */
  volatile uint64_t probe = 0x6e736f6c6964ull;
  uint64_t out = 0;
  nsolid_read one = {(uintptr_t)&probe, &out, sizeof out};
  if (VmReadv(&one, 1) == 0 && out == probe) {
    method = kVmReadv;
    return;
  }
  out = 0;
  if (ProcMemRead((uintptr_t)&probe, &out, sizeof out) == 0 && out == probe) {
    method = kProcMem;
    return;
  }
  method = kNone;
}

int nsolid_selfreadv(const nsolid_read* reads, size_t n) {
  Choose();
  if (method == kVmReadv) {
    const size_t batch = IOV_MAX < NSOLID_READ_BATCH ? IOV_MAX : NSOLID_READ_BATCH;
    for (size_t at = 0; at < n; at += batch) {
      size_t k = n - at < batch ? n - at : batch;
      int r = VmReadv(reads + at, k);
      if (r == -2) {
        /* Refused after it worked once (a policy loaded later). */
        method = kProcMem;
        return nsolid_selfreadv(reads + at, n - at);
      }
      if (r != 0) return -1;
    }
    return 0;
  }
  if (method == kProcMem) {
    for (size_t i = 0; i < n; i++)
      if (ProcMemRead(reads[i].addr, reads[i].buf, reads[i].len) != 0) return -1;
    return 0;
  }
  return -1;
}

int nsolid_selfread(uintptr_t addr, void* buf, size_t len) {
  if (len == 0) return 0;
  nsolid_read one = {addr, buf, len};
  return nsolid_selfreadv(&one, 1);
}

const char* nsolid_selfread_method(void) {
  Choose();
  switch (method) {
    case kVmReadv:
      return "process_vm_readv";
    case kProcMem:
      return "/proc/self/mem";
    default:
      return "none";
  }
}

#endif
