#include "core/process.h"

#include <dirent.h>
#include <sys/resource.h>
#include <sys/utsname.h>
#include <time.h>
#include <pthread.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <thread>

#ifdef __linux__
#include <sys/sysinfo.h>
#endif
#ifdef __APPLE__
#include <mach/mach.h>
#include <sys/sysctl.h>
#include <libproc.h>
#endif

namespace nsolid {

namespace {

uint64_t ClockNs(clockid_t id) {
  timespec ts{};
  clock_gettime(id, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

std::string NodeArch(const std::string& machine) {
  if (machine == "x86_64" || machine == "amd64") return "x64";
  if (machine == "aarch64" || machine == "arm64") return "arm64";
  if (machine == "i386" || machine == "i686") return "ia32";
  if (machine.rfind("arm", 0) == 0) return "arm";
  return machine;
}

#ifdef __linux__
std::string ReadFile(const char* path) {
  std::ifstream f(path);
  std::stringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

// /proc/self/stat's fields after the command name, which may hold spaces.
bool StatFields(std::string* rest) {
  std::string stat = ReadFile("/proc/self/stat");
  size_t close = stat.rfind(')');
  if (close == std::string::npos) return false;
  *rest = stat.substr(close + 2);
  return true;
}

uint64_t CountEntries(const char* dir) {
  DIR* d = opendir(dir);
  if (d == nullptr) return 0;
  uint64_t n = 0;
  while (dirent* e = readdir(d)) {
    if (e->d_name[0] != '.') n++;
  }
  closedir(d);
  return n;
}
#endif

}  // namespace

uint64_t MonotonicNs() { return ClockNs(CLOCK_MONOTONIC); }
uint64_t UnixNs() { return ClockNs(CLOCK_REALTIME); }

bool WaitForThreadsToEnd(const char* const* prefixes, size_t count, unsigned timeout_ms,
                         std::string* left) {
#ifdef __linux__
  const uint64_t deadline = MonotonicNs() + uint64_t{timeout_ms} * 1000000;
  for (;;) {
    const bool last = MonotonicNs() >= deadline;
    bool found = false;
    if (DIR* d = opendir("/proc/self/task")) {
      while (struct dirent* e = readdir(d)) {
        if (e->d_name[0] == '.') continue;
        char path[300], comm[32] = {0};
        snprintf(path, sizeof path, "/proc/self/task/%s/comm", e->d_name);
        FILE* f = fopen(path, "re");
        if (f == nullptr) continue;  // it just ended
        size_t n = fread(comm, 1, sizeof comm - 1, f);
        fclose(f);
        if (n > 0 && comm[n - 1] == '\n') n--;
        comm[n] = '\0';
        bool match = false;
        for (size_t i = 0; i < count && !match; i++)
          match = strncmp(comm, prefixes[i], strlen(prefixes[i])) == 0;
        if (!match) continue;
        found = true;
        if (!last || left == nullptr) break;
        if (!left->empty()) *left += ", ";
        *left += comm;
      }
      closedir(d);
    }
    if (!found) return true;
    if (last) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
#else
  (void)prefixes;
  (void)count;
  (void)timeout_ms;
  (void)left;
  return true;
#endif
}

uint64_t NativeThreadId() {
#if defined(__APPLE__)
  uint64_t tid = 0;
  pthread_threadid_np(nullptr, &tid);
  return tid;
#else
  return static_cast<uint64_t>(syscall(SYS_gettid));
#endif
}

HostInfo ReadHostInfo() {
  HostInfo h;
  char name[256] = {0};
  if (gethostname(name, sizeof(name) - 1) == 0) h.hostname = name;
  utsname u{};
  if (uname(&u) == 0) {
    h.arch = NodeArch(u.machine);
    h.kernel_release = u.release;
  }
  h.cpu_cores = std::thread::hardware_concurrency();
#ifdef __linux__
  h.platform = "linux";
  std::istringstream cpuinfo(ReadFile("/proc/cpuinfo"));
  for (std::string line; std::getline(cpuinfo, line);) {
    if (line.rfind("model name", 0) == 0 || line.rfind("Model", 0) == 0) {
      size_t colon = line.find(':');
      if (colon != std::string::npos) {
        h.cpu_model = line.substr(line.find_first_not_of(" \t", colon + 1));
        break;
      }
    }
  }
  struct sysinfo si{};
  if (sysinfo(&si) == 0) h.total_mem = static_cast<uint64_t>(si.totalram) * si.mem_unit;
  // starttime is clock ticks after boot, on the boot-time clock, which keeps
  // counting while the host sleeps; the monotonic clock doesn't.
  std::string rest;
  if (StatFields(&rest)) {
    std::istringstream fields(rest);
    std::string field;
    unsigned long long start_ticks = 0;
    for (int i = 3; i <= 22 && fields >> field; i++) {
      if (i == 22) start_ticks = std::stoull(field);
    }
    long hz = sysconf(_SC_CLK_TCK);
    if (start_ticks > 0 && hz > 0) {
      uint64_t start_boot_ns = start_ticks * (1000000000ull / static_cast<uint64_t>(hz));
      uint64_t now_boot = ClockNs(CLOCK_BOOTTIME);
      uint64_t age = now_boot > start_boot_ns ? now_boot - start_boot_ns : 0;
      uint64_t now_mono = MonotonicNs();
      h.process_start_mono_ns = now_mono > age ? now_mono - age : 0;
      h.process_start_ms = (UnixNs() - age) / 1000000;
    }
  }
#elif defined(__APPLE__)
  h.platform = "darwin";
  char model[256] = {0};
  size_t len = sizeof(model) - 1;
  if (sysctlbyname("machdep.cpu.brand_string", model, &len, nullptr, 0) == 0) h.cpu_model = model;
  uint64_t mem = 0;
  len = sizeof(mem);
  if (sysctlbyname("hw.memsize", &mem, &len, nullptr, 0) == 0) h.total_mem = mem;
  proc_bsdinfo info{};
  if (proc_pidinfo(getpid(), PROC_PIDTBSDINFO, 0, &info, sizeof(info)) == sizeof(info)) {
    uint64_t start_ns = static_cast<uint64_t>(info.pbi_start_tvsec) * 1000000000ull +
                        static_cast<uint64_t>(info.pbi_start_tvusec) * 1000ull;
    uint64_t now = UnixNs();
    uint64_t age = now > start_ns ? now - start_ns : 0;
    h.process_start_ms = start_ns / 1000000;
    uint64_t now_mono = MonotonicNs();
    h.process_start_mono_ns = now_mono > age ? now_mono - age : 0;
  }
#endif
  if (h.process_start_ms == 0) {
    h.process_start_ms = UnixNs() / 1000000;
    h.process_start_mono_ns = MonotonicNs();
  }
  return h;
}

bool SampleProcess(const HostInfo& host, ProcessSample* s) {
  s->time_unix_ns = UnixNs();
  s->mono_ns = MonotonicNs();
  s->uptime_s = s->mono_ns > host.process_start_mono_ns
                    ? static_cast<double>(s->mono_ns - host.process_start_mono_ns) / 1e9
                    : 0;
  rusage ru{};
  bool any = false;
  if (getrusage(RUSAGE_SELF, &ru) == 0) {
    any = true;
    s->cpu_user_s = ru.ru_utime.tv_sec + ru.ru_utime.tv_usec / 1e6;
    s->cpu_system_s = ru.ru_stime.tv_sec + ru.ru_stime.tv_usec / 1e6;
    s->minor_faults = ru.ru_minflt;
    s->major_faults = ru.ru_majflt;
    s->swaps = ru.ru_nswap;
    s->block_in = ru.ru_inblock;
    s->block_out = ru.ru_oublock;
    s->ipc_sent = ru.ru_msgsnd;
    s->ipc_received = ru.ru_msgrcv;
    s->signals = ru.ru_nsignals;
    s->ctx_voluntary = ru.ru_nvcsw;
    s->ctx_involuntary = ru.ru_nivcsw;
  }
#ifdef __linux__
  long page = sysconf(_SC_PAGESIZE);
  unsigned long long size = 0, resident = 0;
  if (FILE* f = fopen("/proc/self/statm", "r")) {
    if (fscanf(f, "%llu %llu", &size, &resident) == 2) {
      s->vms = size * page;
      s->rss = resident * page;
      any = true;
    }
    fclose(f);
  }
  s->threads = CountEntries("/proc/self/task");
  s->fds = CountEntries("/proc/self/fd");
  s->has_fds = s->fds > 0;
  struct sysinfo si{};
  if (sysinfo(&si) == 0) {
    s->free_mem = static_cast<uint64_t>(si.freeram) * si.mem_unit;
    s->total_mem = static_cast<uint64_t>(si.totalram) * si.mem_unit;
    for (int i = 0; i < 3; i++) s->load[i] = si.loads[i] / 65536.0;
    s->system_uptime_s = si.uptime;
  }
  // MemAvailable is what Node.js's os.freemem() reports since 18.
  std::istringstream meminfo(ReadFile("/proc/meminfo"));
  for (std::string line; std::getline(meminfo, line);) {
    unsigned long long kb = 0;
    if (sscanf(line.c_str(), "MemAvailable: %llu kB", &kb) == 1) {
      s->free_mem = kb * 1024;
      break;
    }
  }
#elif defined(__APPLE__)
  mach_task_basic_info_data_t info{};
  mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
  if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info),
                &count) == KERN_SUCCESS) {
    s->rss = info.resident_size;
    s->vms = info.virtual_size;
    any = true;
  }
  s->total_mem = host.total_mem;
  double loads[3];
  if (getloadavg(loads, 3) == 3)
    for (int i = 0; i < 3; i++) s->load[i] = loads[i];
#endif
  return any;
}

}  // namespace nsolid
