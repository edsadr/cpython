// What the operating system says about the host and the process. Read on
// the agent's I/O thread, which never holds a Python thread state.
#pragma once

#include <cstdint>
#include <string>

namespace nsolid {

struct HostInfo {
  std::string hostname;
  std::string platform;  // as Node.js names it: linux, darwin
  std::string arch;      // as Node.js names it: x64, arm64
  std::string cpu_model;
  std::string kernel_release;
  uint32_t cpu_cores = 0;
  uint64_t total_mem = 0;
  // When the process started: milliseconds since the epoch, and nanoseconds
  // on the monotonic clock that time.monotonic_ns() reads.
  uint64_t process_start_ms = 0;
  uint64_t process_start_mono_ns = 0;
};

HostInfo ReadHostInfo();

struct ProcessSample {
  uint64_t time_unix_ns = 0;
  uint64_t mono_ns = 0;
  // Running totals since the process started.
  double cpu_user_s = 0;
  double cpu_system_s = 0;
  uint64_t minor_faults = 0, major_faults = 0, swaps = 0;
  uint64_t block_in = 0, block_out = 0, ipc_sent = 0, ipc_received = 0;
  uint64_t signals = 0, ctx_voluntary = 0, ctx_involuntary = 0;
  // Current values.
  uint64_t rss = 0, vms = 0, threads = 0, fds = 0;
  bool has_fds = false;
  uint64_t free_mem = 0, total_mem = 0;
  double load[3] = {0, 0, 0};
  uint64_t system_uptime_s = 0;
  double uptime_s = 0;
};

// False only if nothing could be read.
bool SampleProcess(const HostInfo& host, ProcessSample* out);

uint64_t MonotonicNs();
uint64_t UnixNs();
// The calling thread's id, as threading.get_native_id() gives it.
uint64_t NativeThreadId();

// Waits up to timeout_ms until no thread of the process has a name that
// starts with one of prefixes (Linux's /proc/self/task/*/comm); whether none
// is left. If some are, left (when given) names them, comma-separated.
// Elsewhere it returns true at once.
bool WaitForThreadsToEnd(const char* const* prefixes, size_t count, unsigned timeout_ms,
                         std::string* left = nullptr);

}  // namespace nsolid
