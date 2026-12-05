#include "py/worker.h"

#include <new>

#include "core/process.h"
#include "py/attach.h"

namespace nsolid::py {

void Worker::Start() {
  std::lock_guard<std::mutex> lock(mu_);
  if (started_) return;
  started_ = true;
  stopping_ = false;
  thread_ = std::thread([this] { Run(); });
}

void Worker::ForgetAfterFork() {
  new (&mu_) std::mutex();
  new (&cv_) std::condition_variable();
  new (&jobs_) std::deque<std::function<void()>>();
  new (&thread_) std::thread();
  started_ = false;
  stopping_ = false;
  native_id_ = 0;
}

void Worker::Stop() {
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (!started_) return;
    stopping_ = true;
    jobs_.clear();
  }
  cv_.notify_all();
  if (thread_.joinable()) thread_.join();
  std::lock_guard<std::mutex> lock(mu_);
  started_ = false;
}

bool Worker::Post(std::function<void()> job) {
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (!started_ || stopping_) return false;
    jobs_.push_back(std::move(job));
  }
  cv_.notify_one();
  return true;
}

void Worker::Run() {
  native_id_ = nsolid::NativeThreadId();
  for (;;) {
    std::function<void()> job;
    {
      std::unique_lock<std::mutex> lock(mu_);
      cv_.wait(lock, [this] { return stopping_ || !jobs_.empty(); });
      if (stopping_) {
        native_id_ = 0;
        return;
      }
      job = std::move(jobs_.front());
      jobs_.pop_front();
    }
    WithThreadState(job);
  }
}

}  // namespace nsolid::py
