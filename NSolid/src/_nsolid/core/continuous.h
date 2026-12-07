// Continuous CPU profiles, N|Solid's contCpuProfile for Python. A thread of
// the agent's own reads the stack of every Python thread on a CPU, 19 times
// a second, and gathers the samples into one-second windows per thread.
// Every contCpuProfileInterval the windows that ended leave as one OTLP
// Profiles export, in the shape N|Solid's eBPF profiler sends, so the
// Console stores and shows them as it does eBPF profiles.
//
// Like profile.h, this file never includes Python.h: the stacks come from a
// StackSampler.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "core/otlp.h"
#include "core/profile.h"

namespace opentelemetry::proto::collector::profiles::v1development {
class ExportProfilesServiceRequest;
}

namespace nsolid {

using ProfilesRequest = opentelemetry::proto::collector::profiles::v1development::
    ExportProfilesServiceRequest;

struct ContinuousOptions {
  uint64_t period_ns = 1000000000ull / 19;  // 19 a second: off any round timer's beat
  uint64_t export_ms = 30000;               // contCpuProfileInterval
  uint64_t window_ns = 1000000000ull;
  // Samples kept between two exports; past it, new ones are dropped.
  size_t max_samples = 200000;
};

// One sample: when, on which thread (0 for the main thread, as N|Solid names
// it, else the native id), and which stack.
struct ContinuousSample {
  uint64_t unix_ns = 0;
  uint64_t thread = 0;
  uint32_t stack = 0;
};

// A stack as sampled: frames innermost first, their function ids the
// profiler's own (not a sampler's), with a pseudo frame on top for time
// outside Python code.
struct ContinuousStack {
  std::vector<StackFrame> frames;
  Pseudo leaf = Pseudo::kNone;
};

// Builds one export from samples. Each thread is a resource of its own,
// with thread.id; each window of each thread one profile, of one sample per
// observation (values [1], its timestamp).
void BuildProfiles(const ResourceInfo& resource, const ContinuousOptions& options,
                   const std::vector<ProfileFunction>& functions,
                   const std::vector<ContinuousStack>& stacks,
                   const std::vector<ContinuousSample>& samples, ProfilesRequest* out);

class ContinuousProfiler {
 public:
  // A new sampler, or null with the reason. The profiler takes a fresh one
  // at every export: a sampler names functions by their objects' addresses,
  // which a long run frees and reuses.
  using NewSampler = std::function<std::unique_ptr<StackSampler>(std::string* error)>;
  // On the profiler's thread, with each export of the interval.
  using Exported = std::function<void(std::shared_ptr<ProfilesRequest>, size_t samples)>;

  // False from Start() if new_sampler gives none.
  ContinuousProfiler(NewSampler new_sampler, std::function<ResourceInfo()> resource,
                     ContinuousOptions options, Exported exported);
  ~ContinuousProfiler();

  bool Start(std::string* error);
  // Ends sampling and joins. The windows not yet exported, the one under
  // way included, come back as one more export; null if there are none.
  std::shared_ptr<ProfilesRequest> Stop();

  const ContinuousOptions& options() const { return options_; }
  // Samples dropped with max_samples waiting.
  uint64_t dropped() const { return dropped_; }

 private:
  void Run();
  void Tick();
  // The samples of windows that ended before now (all of them if all), as
  // an export, and how many; null if there are none.
  std::shared_ptr<ProfilesRequest> Take(bool all, size_t* count);
  uint32_t Intern(const std::vector<StackFrame>& frames, Pseudo leaf);
  // Keeps the stacks and functions the waiting samples use, renumbered.
  void Compact();

  const NewSampler new_sampler_;
  std::unique_ptr<StackSampler> sampler_;
  const std::function<ResourceInfo()> resource_;
  const ContinuousOptions options_;
  const Exported exported_;

  // The profiler thread's own.
  ThreadStates states_;
  std::vector<StackSampler::Thread> threads_;
  std::vector<StackFrame> frames_;
  std::vector<uint64_t> seen_;
  std::vector<ProfileFunction> functions_;
  std::unordered_map<uint32_t, uint32_t> function_ids_;  // the sampler's id -> ours
  std::vector<ContinuousStack> stacks_;
  std::unordered_map<std::string, uint32_t> stack_ids_;
  std::vector<ContinuousSample> samples_;
  std::string key_;

  std::mutex mu_;
  std::condition_variable cv_;
  bool started_ = false;
  bool stopping_ = false;
  std::shared_ptr<ProfilesRequest> last_;  // Stop()'s
  std::thread thread_;
  std::atomic<uint64_t> dropped_{0};
};

}  // namespace nsolid
