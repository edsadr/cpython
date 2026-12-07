// CPU profiles: a thread of the agent's own samples the interpreter's stacks
// 100 times a second, without the GIL, and builds V8's .cpuprofile from
// them, so the Console reads a Python profile as it reads a Node.js one.
//
// What reads the stacks is a StackSampler, from src/_nsolid/py; this file
// never includes Python.h.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace nsolid {

// A Python function, as the profile names it.
struct ProfileFunction {
  std::string name;  // the code object's qualified name
  std::string file;  // co_filename
  int first_line = 0;  // 1-based
};

struct StackFrame {
  uint32_t function = 0;  // StackSampler::Function()
  int line = 0;  // 1-based; 0 if unknown
};

// Reads the interpreter's threads and stacks. Used by one thread at a time.
class StackSampler {
 public:
  struct Thread {
    uint64_t native_id = 0;
    uint64_t handle = 0;
    bool main = false;
  };
  // The main interpreter's GIL, as one read finds it.
  struct Gil {
    bool locked = false;
    // Another thread waited past the switch interval and asked the holder
    // to let go.
    bool requested = false;
    uint64_t switches = 0;  // bumped each time another thread takes it
    uint64_t holder = 0;    // the last holder, as a Stack() handle
    uint64_t holder_native_id = 0;
  };
  virtual ~StackSampler() = default;
  // False if the list couldn't be read this time.
  virtual bool Threads(std::vector<Thread>* out) = 0;
  // Innermost first. False if the stack couldn't be read whole this time.
  virtual bool Stack(uint64_t handle, std::vector<StackFrame>* out) = 0;
  virtual const ProfileFunction& Function(uint32_t id) const = 0;
  // The native id of the thread the garbage collector runs on, or 0.
  virtual uint64_t GcThread() = 0;
  // False if the GIL can't be read (or there is none).
  virtual bool ReadGil(Gil* out) { return false; }
};

// The line of the instruction at addrq (in code units), from a code
// object's location table (co_linetable, the format of CPython 3.11 and
// later): first_line when addrq is negative, 0 when it has no line.
int LineForInstruction(const std::string& table, int first_line, int addrq);
// The same on raw bytes; allocates nothing, so a signal handler may call it.
int LineForInstruction(const uint8_t* table, size_t size, int first_line, int addrq);

// Whether a thread is on a CPU: Linux's run state in /proc, read through a
// descriptor kept open per thread. Elsewhere every thread counts as running.
class ThreadStates {
 public:
  ~ThreadStates();
  bool Running(uint64_t native_id);
  // Closes the descriptors of threads not in keep.
  void Prune(const std::vector<uint64_t>& keep);

 private:
  std::unordered_map<uint64_t, int> fds_;
};

// Time outside Python code, under V8's names.
enum class Pseudo { kNone, kProgram, kIdle, kGarbageCollector };

// Samples into a .cpuprofile. Node 1 is (root). With every thread in one
// profile, the main thread's stacks start at (root) and every other
// thread's under a node of its own, "(thread: <name>)".
class CpuProfileBuilder {
 public:
  explicit CpuProfileBuilder(const StackSampler* sampler, bool split_threads);
  // frames innermost first. leaf: (program) for a running thread with no
  // Python frame, (garbage collector) on top of the stack that collects,
  // (idle) when no thread ran. delta_us: since the previous sample.
  void Add(uint64_t delta_us, uint64_t native_id, bool main, const std::vector<StackFrame>& frames,
           Pseudo leaf);
  size_t samples() const { return samples_.size(); }
  // The threads that have a node of their own.
  std::vector<uint64_t> SplitThreads() const;
  std::string Json(uint64_t start_us, uint64_t end_us,
                   const std::map<uint64_t, std::string>& thread_names) const;

 private:
  struct Node {
    explicit Node(int64_t k, uint64_t t = 0) : key(k), thread(t) {}
    int64_t key;  // >= 0 a function id; < 0 a pseudo frame or a thread
    uint64_t thread = 0;
    uint32_t hits = 0;
    std::vector<uint32_t> children;
    std::map<int, uint32_t> lines;  // line -> hits
  };
  uint32_t Child(uint32_t parent, int64_t key, uint64_t thread = 0);

  const StackSampler* sampler_;
  bool split_threads_;
  std::vector<Node> nodes_;
  std::vector<std::unordered_map<int64_t, uint32_t>> index_;
  std::unordered_map<uint64_t, uint32_t> thread_nodes_;
  std::vector<uint32_t> samples_;
  std::vector<uint64_t> deltas_;
};

struct ProfileOptions {
  uint64_t thread_id = 0;  // 0: every Python thread; else one native thread id
  uint64_t duration_ms = 10000;
  uint64_t interval_us = 10000;
};

// One profile, sampled on a thread of its own from start until the
// duration ends, Stop() is called, or the one thread it samples ends.
class CpuProfiler {
 public:
  CpuProfiler(std::unique_ptr<StackSampler> sampler, ProfileOptions options);
  ~CpuProfiler();

  // done runs on the profiler's thread once sampling ends. False, and done
  // never runs, if the one thread asked for isn't there.
  bool Start(std::function<void()> done);
  // Ends sampling early and joins. Safe to call more than once.
  void Stop();

  // After done.
  std::string Json(const std::map<uint64_t, std::string>& thread_names) const;
  std::vector<uint64_t> SplitThreads() const { return builder_.SplitThreads(); }
  size_t samples() const { return builder_.samples(); }
  uint64_t start_unix_ms() const { return start_unix_ms_; }
  uint64_t end_unix_ms() const { return end_unix_ms_; }

 private:
  void Run(std::function<void()> done);
  // False if it added no sample.
  bool Tick(uint64_t delta_us);

  std::unique_ptr<StackSampler> sampler_;
  const ProfileOptions options_;
  CpuProfileBuilder builder_;
  ThreadStates states_;
  std::vector<StackSampler::Thread> threads_;
  std::vector<StackFrame> frames_;
  std::vector<uint64_t> seen_;

  std::mutex mu_;
  std::condition_variable cv_;
  bool stopping_ = false;
  std::thread thread_;

  uint64_t start_us_ = 0, end_us_ = 0;
  uint64_t start_unix_ms_ = 0, end_unix_ms_ = 0;
  bool thread_gone_ = false;
};

}  // namespace nsolid
