// The Python worker (T2): a native thread that attaches to the interpreter
// only to run a job, then detaches. Not a threading.Thread: Python's
// threading module never sees it, and it never keeps the process alive.
#pragma once

#include <condition_variable>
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

 private:
  void Run();

  std::mutex mu_;
  std::condition_variable cv_;
  std::deque<std::function<void()>> jobs_;
  bool stopping_ = false;
  bool started_ = false;
  std::thread thread_;
};

}  // namespace nsolid::py
