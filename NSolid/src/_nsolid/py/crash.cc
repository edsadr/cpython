#include "py/crash.h"

#include <atomic>
#include <new>
#include <thread>

#include "core/log.h"
#include "core/profile.h"
#include "py/unwind.h"

#ifdef __linux__
#include <errno.h>
#include <fcntl.h>
#include <semaphore.h>
#include <signal.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#endif

namespace nsolid::py {

#ifdef __linux__

namespace {

constexpr int kSignals[] = {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT};
constexpr int kMaxFrames = 100;  // faulthandler's depth
constexpr int kMaxThreads = 1024;
constexpr long kWaitMs = 3000;   // for the Console, from the handler

// Everything the handler touches, set up before it can run.
struct sigaction previous[NSIG];
bool installed = false;
int spool_fd = -1;
char agent_id[48];
char record[64 * 1024];
size_t record_len = 0;
char record_name[128];
char tmp_name[136];
nsolid_pythread threads[kMaxThreads];
nsolid_pyframe frames[kMaxFrames];
char* scratch = nullptr;
char qualname[512];
char filename[2048];
uint8_t linetable[32 * 1024];
char comm[32];
alignas(16) char alt_stack[128 * 1024];

sem_t wake;
std::atomic<bool> watching{false};
std::atomic<bool> stop_watcher{false};
std::atomic<int> acked{0};
std::atomic<pid_t> crashing{0};  // the thread in the handler
// Never destroyed: a process that ends by exit() without finalizing Python
// (uWSGI's master) still has it running, and destroying it would abort.
std::thread& watcher = *new std::thread();
pid_t watcher_pid = 0;
std::function<bool(const CrashRecord&)> send_fn;

pid_t Tid() { return static_cast<pid_t>(syscall(SYS_gettid)); }

void SleepMs(long ms) {
  struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
  while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
  }
}

// Appending to a fixed buffer, async-signal-safe.
struct Out {
  char* buf;
  size_t cap;
  size_t len = 0;
  void Str(const char* s, size_t n) {
    for (size_t i = 0; i < n && len + 1 < cap; i++) buf[len++] = s[i];
  }
  void Str(const char* s) { Str(s, strlen(s)); }
  // Without newlines: the record is line-based.
  void Line(const char* s, size_t n) {
    for (size_t i = 0; i < n && len + 1 < cap; i++) buf[len++] = s[i] == '\n' ? ' ' : s[i];
  }
  void Dec(uint64_t v) {
    char t[24];
    int i = 0;
    do t[i++] = static_cast<char>('0' + v % 10);
    while ((v /= 10) != 0);
    while (i > 0 && len + 1 < cap) buf[len++] = t[--i];
  }
  void Hex(uint64_t v) {
    Str("0x");
    char t[16];
    int i = 0;
    do t[i++] = "0123456789abcdef"[v & 15];
    while ((v >>= 4) != 0);
    while (i > 0 && len + 1 < cap) buf[len++] = t[--i];
  }
  void Char(char c) {
    if (len + 1 < cap) buf[len++] = c;
  }
};

const char* Name(int sig) {
  switch (sig) {
    case SIGSEGV: return "SIGSEGV";
    case SIGBUS: return "SIGBUS";
    case SIGFPE: return "SIGFPE";
    case SIGILL: return "SIGILL";
    case SIGABRT: return "SIGABRT";
  }
  return "SIG?";
}

const char* Description(int sig) {
  switch (sig) {
    case SIGSEGV: return "Segmentation fault";
    case SIGBUS: return "Bus error";
    case SIGFPE: return "Floating-point exception";
    case SIGILL: return "Illegal instruction";
    case SIGABRT: return "Aborted";
  }
  return "Fatal signal";
}

// What the kernel calls the thread, from /proc; empty if it can't say.
void ReadComm(pid_t tid) {
  comm[0] = '\0';
  char path[64];
  Out p{path, sizeof path};
  p.Str("/proc/self/task/");
  p.Dec(static_cast<uint64_t>(tid));
  p.Str("/comm");
  path[p.len] = '\0';
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return;
  ssize_t n = read(fd, comm, sizeof comm - 1);
  close(fd);
  if (n <= 0) return;
  while (n > 0 && (comm[n - 1] == '\n' || comm[n - 1] == '\0')) n--;
  comm[n] = '\0';
}

size_t Clamp(int64_t n, size_t cap) { return static_cast<size_t>(n) < cap ? n : cap; }

// The crashing thread's Python frames, outermost first, as a traceback.
void Traceback(Out* o, pid_t tid) {
  int n = -1;
  int nthreads = scratch != nullptr ? nsolid_unwind_threads(threads, kMaxThreads) : -1;
  for (int i = 0; i < nthreads; i++) {
    if (threads[i].native_id == static_cast<uint64_t>(tid)) {
      n = nsolid_unwind_stack(threads[i].tstate, frames, kMaxFrames, scratch);
      break;
    }
  }
  if (n <= 0) {
    o->Str("No Python frames in thread ");
    o->Dec(static_cast<uint64_t>(tid));
    o->Str(" (");
    o->Str(comm);
    o->Str(").\n");
    return;
  }
  o->Str("Traceback (most recent call last):\n");
  if (n == kMaxFrames) o->Str("  ...\n");
  for (int i = n - 1; i >= 0; i--) {
    const nsolid_pyframe& f = frames[i];
    int64_t fl = nsolid_unwind_str(f.filename, filename, sizeof filename);
    int64_t ql = nsolid_unwind_str(f.qualname, qualname, sizeof qualname);
    int64_t tl = nsolid_unwind_bytes(f.linetable, reinterpret_cast<char*>(linetable),
                                     sizeof linetable);
    int line = tl >= 0 && static_cast<size_t>(tl) <= sizeof linetable
                   ? LineForInstruction(linetable, static_cast<size_t>(tl), f.firstlineno,
                                        f.addrq)
                   : f.firstlineno;
    o->Str("  File \"");
    if (fl >= 0) o->Line(filename, Clamp(fl, sizeof filename));
    o->Str("\", line ");
    o->Dec(line > 0 ? static_cast<uint64_t>(line) : 0);
    o->Str(", in ");
    if (ql >= 0) o->Line(qualname, Clamp(ql, sizeof qualname));
    o->Char('\n');
  }
}

void Build(int sig, siginfo_t* info, pid_t tid) {
  Out o{record, sizeof record};
  struct timespec now;
  clock_gettime(CLOCK_REALTIME, &now);
  const bool has_address = sig != SIGABRT && info != nullptr && info->si_code > 0;
  ReadComm(tid);
  o.Str("nsolid-crash 1\nagent ");
  o.Str(agent_id);
  o.Str("\npid ");
  o.Dec(static_cast<uint64_t>(getpid()));
  o.Str("\nsignal ");
  o.Dec(static_cast<uint64_t>(sig));
  o.Char(' ');
  o.Str(Name(sig));
  o.Str("\ntime ");
  o.Dec(static_cast<uint64_t>(now.tv_sec) * 1000 + static_cast<uint64_t>(now.tv_nsec) / 1000000);
  o.Str("\nmessage ");
  o.Str(Description(sig));
  o.Str(" (");
  o.Str(Name(sig));
  o.Str(")");
  if (has_address) {
    o.Str(" at ");
    o.Hex(reinterpret_cast<uintptr_t>(info->si_addr));
  }
  o.Str(" in thread ");
  o.Dec(static_cast<uint64_t>(tid));
  if (comm[0] != '\0') {
    o.Str(" (");
    o.Line(comm, strlen(comm));
    o.Char(')');
  }
  o.Str("\nstack\n");
  Traceback(&o, tid);
  o.Str(Name(sig));
  o.Str(": ");
  o.Str(Description(sig));
  if (has_address) {
    o.Str(" at ");
    o.Hex(reinterpret_cast<uintptr_t>(info->si_addr));
  }
  o.Char('\n');
  record_len = o.len;
}

// The record, written whole under a temporary name and then renamed, so a
// reader never sees half of one.
bool Spool() {
  if (spool_fd < 0) return false;
  int fd = openat(spool_fd, tmp_name, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (fd < 0) return false;
  size_t done = 0;
  while (done < record_len) {
    ssize_t w = write(fd, record + done, record_len - done);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) break;
    done += static_cast<size_t>(w);
  }
  close(fd);
  if (done != record_len || renameat(spool_fd, tmp_name, spool_fd, record_name) != 0) {
    unlinkat(spool_fd, tmp_name, 0);
    return false;
  }
  return true;
}

// Hands the signal to the handler that was there before ours (faulthandler's
// prints Python's report), or to the default action, which ends the process.
// A fault the hardware raised happens again once the handler returns, now
// with the previous handler and the real context; a sent one (kill, raise,
// abort) is sent again.
void PassOn(int sig, siginfo_t* info) {
  sigaction(sig, &previous[sig], nullptr);
  if (sig == SIGABRT || info == nullptr || info->si_code <= 0) raise(sig);
}

void Handler(int sig, siginfo_t* info, void*) {
  const int saved_errno = errno;
  if (agent_id[0] == '\0') {  // no agent running: nothing to record
    PassOn(sig, info);
    errno = saved_errno;
    return;
  }
  const pid_t tid = Tid();
  pid_t expected = 0;
  if (!crashing.compare_exchange_strong(expected, tid)) {
    if (expected != tid) {
      // Another thread is writing its record: give it the time it needs.
      SleepMs(kWaitMs + 500);
    }
    // Or this thread crashed again inside the handler: no second record.
    PassOn(sig, info);
    errno = saved_errno;
    return;
  }
  Build(sig, info, tid);
  bool spooled = Spool();
  if (watching.load()) {
    acked = 0;
    sem_post(&wake);
    for (long waited = 0; waited < kWaitMs && acked.load() == 0; waited += 10) SleepMs(10);
    if (acked.load() == 1 && spooled) unlinkat(spool_fd, record_name, 0);
  }
  PassOn(sig, info);
  errno = saved_errno;
}

void SetNames() {
  Out n{record_name, sizeof record_name};
  n.Str("crash-");
  n.Str(agent_id);
  n.Char('-');
  n.Dec(static_cast<uint64_t>(getpid()));
  n.Str(".txt");
  record_name[n.len] = '\0';
  Out t{tmp_name, sizeof tmp_name};
  t.Str(record_name);
  t.Str(".tmp");
  tmp_name[t.len] = '\0';
}

void WatchLoop() {
  for (;;) {
    while (sem_wait(&wake) != 0 && errno == EINTR) {
    }
    if (stop_watcher.load()) return;
    CrashRecord r;
    bool ok = ParseCrashRecord(std::string(record, record_len), &r) && send_fn && send_fn(r);
    acked = ok ? 1 : 2;
  }
}

}  // namespace

std::string InstallCrashHandlers() {
  static std::string dir;
  if (installed) return dir;
  installed = true;
  dir = OpenCrashDir(&spool_fd);
  size_t need = nsolid_unwind_scratch_size(kMaxFrames);
  // Without a working unwinder (InitSampler failed) the records have no
  // Python frames.
  if (nsolid_unwind_threads(threads, 1) >= 0) scratch = new char[need];
  // An alternate stack for this thread, so a stack overflow still gets a
  // record; faulthandler may have given it one already.
  stack_t current;
  if (sigaltstack(nullptr, &current) == 0 && (current.ss_flags & SS_DISABLE)) {
    stack_t ss = {};
    ss.ss_sp = alt_stack;
    ss.ss_size = sizeof alt_stack;
    sigaltstack(&ss, nullptr);
  }
  for (int sig : kSignals) {
    struct sigaction sa = {};
    sa.sa_sigaction = Handler;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(sig, &sa, &previous[sig]);
  }
  return dir;
}

void SetCrashAgent(const std::string& id) {
  size_t n = id.size() < sizeof agent_id - 1 ? id.size() : sizeof agent_id - 1;
  memcpy(agent_id, id.data(), n);
  agent_id[n] = '\0';
  SetNames();
}

void StartCrashWatcher(std::function<bool(const CrashRecord&)> send) {
  if (watching.load() && watcher_pid == getpid()) return;
  if (watcher_pid != getpid() && watcher.joinable()) {
    // A parent's thread, copied by a fork() that didn't stop it first: there
    // is no such thread here, so the handle is dropped without a join.
    new (&watcher) std::thread();
  }
  // After fork() the child's copy of the semaphore is stale too.
  sem_init(&wake, 0, 0);
  send_fn = std::move(send);
  stop_watcher = false;
  watcher = std::thread(WatchLoop);
  watcher_pid = getpid();
  watching = true;
}

void ForgetCrashWatcherAfterFork() {
  agent_id[0] = '\0';
  watching = false;
  if (watcher.joinable()) new (&watcher) std::thread();
  watcher_pid = 0;
}

void StopCrashWatcher() {
  if (!watching.load() || watcher_pid != getpid()) return;
  watching = false;
  stop_watcher = true;
  sem_post(&wake);
  watcher.join();
}

#else  // !__linux__

std::string InstallCrashHandlers() { return {}; }
void SetCrashAgent(const std::string&) {}
void StartCrashWatcher(std::function<bool(const CrashRecord&)>) {}
void StopCrashWatcher() {}
void ForgetCrashWatcherAfterFork() {}

#endif

}  // namespace nsolid::py
