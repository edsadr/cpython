// The Python worker (T2): a native thread that attaches to the interpreter
// only to run a job, then detaches. Not a threading.Thread: Python's
// threading module never sees it, and it never keeps the process alive.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

namespace nsolid::py {

class Worker {
 public:
  void Start();
  // Jobs not yet started are dropped. Call without the GIL: a job may be
  // waiting for it.
  void Stop();
  bool Post(std::function<void()> job);
  // In the child of a fork() that didn't Stop() it first: the thread isn't
  // there, and its lock may be held for good. Leaks what it can't free.
  void ForgetAfterFork();
  // The worker's native thread id while it runs, else 0.
  uint64_t native_id() const { return native_id_; }

 private:
  void Run();

  std::mutex mu_;
  std::condition_variable cv_;
  std::deque<std::function<void()>> jobs_;
  bool stopping_ = false;
  bool started_ = false;
  std::thread thread_;
  std::atomic<uint64_t> native_id_{0};
};

}  // namespace nsolid::py
