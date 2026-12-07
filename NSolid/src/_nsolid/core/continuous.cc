#include "core/continuous.h"

#include <chrono>
#include <cstring>
#include <map>
#include <random>
#include <tuple>

#include "core/process.h"
#include "opentelemetry/proto/collector/profiles/v1development/profiles_service.pb.h"
#include "opentelemetry/proto/profiles/v1development/profiles.pb.h"

namespace nsolid {

namespace pp = opentelemetry::proto::profiles::v1development;

namespace {

const char* PseudoName(Pseudo p) {
  switch (p) {
    case Pseudo::kProgram:
      return "(program)";
    case Pseudo::kGarbageCollector:
      return "(garbage collector)";
    default:
      return nullptr;
  }
}

// One export's dictionary. Index 0 of every table is the empty entry, as
// the protocol asks.
class Dictionary {
 public:
  explicit Dictionary(pp::ProfilesDictionary* d) : d_(d) {
    d_->add_string_table("");
    d_->add_mapping_table();
    d_->add_location_table();
    d_->add_function_table();
    d_->add_link_table();
    d_->add_attribute_table();
    d_->add_stack_table();
    strings_.emplace("", 0);
  }

  int32_t String(const std::string& s) {
    auto [it, added] = strings_.emplace(s, d_->string_table_size());
    if (added) d_->add_string_table(s);
    return it->second;
  }

  int32_t Function(const std::string& name, const std::string& file, int first_line) {
    auto key = std::make_tuple(name, file, first_line);
    auto it = functions_.find(key);
    if (it != functions_.end()) return it->second;
    int32_t id = d_->function_table_size();
    auto* f = d_->add_function_table();
    f->set_name_strindex(String(name));
    f->set_system_name_strindex(f->name_strindex());
    if (!file.empty()) f->set_filename_strindex(String(file));
    if (first_line > 0) f->set_start_line(first_line);
    functions_.emplace(std::move(key), id);
    return id;
  }

  int32_t Location(int32_t function, int line) {
    auto key = std::make_pair(function, line);
    auto it = locations_.find(key);
    if (it != locations_.end()) return it->second;
    int32_t id = d_->location_table_size();
    auto* l = d_->add_location_table()->add_lines();
    l->set_function_index(function);
    if (line > 0) l->set_line(line);
    locations_.emplace(key, id);
    return id;
  }

  int32_t Stack(const std::vector<int32_t>& locations) {
    auto it = stacks_.find(locations);
    if (it != stacks_.end()) return it->second;
    int32_t id = d_->stack_table_size();
    auto* s = d_->add_stack_table();
    for (int32_t l : locations) s->add_location_indices(l);
    stacks_.emplace(locations, id);
    return id;
  }

 private:
  pp::ProfilesDictionary* d_;
  std::map<std::string, int32_t> strings_;
  std::map<std::tuple<std::string, std::string, int>, int32_t> functions_;
  std::map<std::pair<int32_t, int>, int32_t> locations_;
  std::map<std::vector<int32_t>, int32_t> stacks_;
};

void Attribute(google::protobuf::RepeatedPtrField<opentelemetry::proto::common::v1::KeyValue>* a,
               const std::string& key, const std::string& value) {
  auto* kv = a->Add();
  kv->set_key(key);
  kv->mutable_value()->set_string_value(value);
}

}  // namespace

void BuildProfiles(const ResourceInfo& resource, const ContinuousOptions& options,
                   const std::vector<ProfileFunction>& functions,
                   const std::vector<ContinuousStack>& stacks,
                   const std::vector<ContinuousSample>& samples, ProfilesRequest* out) {
  Dictionary dict(out->mutable_dictionary());
  const int32_t samples_str = dict.String("samples"), count_str = dict.String("count"),
                cpu_str = dict.String("cpu"), ns_str = dict.String("nanoseconds");
  // Each of our stacks, as the dictionary's, made on first use.
  std::vector<int32_t> stack_index(stacks.size(), -1);
  auto stack_of = [&](uint32_t id) {
    if (stack_index[id] >= 0) return stack_index[id];
    const ContinuousStack& s = stacks[id];
    std::vector<int32_t> locations;
    if (const char* name = PseudoName(s.leaf))
      locations.push_back(dict.Location(dict.Function(name, "", 0), 0));
    for (const StackFrame& f : s.frames) {
      const ProfileFunction& fn = functions[f.function];
      locations.push_back(dict.Location(dict.Function(fn.name, fn.file, fn.first_line), f.line));
    }
    return stack_index[id] = dict.Stack(locations);
  };

  // Thread, then window, then the samples in the order they came.
  std::map<uint64_t, std::map<uint64_t, std::vector<const ContinuousSample*>>> threads;
  for (const auto& s : samples)
    threads[s.thread][s.unix_ns / options.window_ns * options.window_ns].push_back(&s);

  std::mt19937_64 random(std::random_device{}());
  for (const auto& [thread, windows] : threads) {
    auto* rp = out->add_resource_profiles();
    FillResource(resource, rp->mutable_resource());
    Attribute(rp->mutable_resource()->mutable_attributes(), "thread.id", std::to_string(thread));
    auto* sp = rp->add_scope_profiles();
    sp->mutable_scope()->set_name("nsolid");
    sp->mutable_scope()->set_version(resource.agent_version);
    for (const auto& [start, in_window] : windows) {
      auto* p = sp->add_profiles();
      p->mutable_sample_type()->set_type_strindex(samples_str);
      p->mutable_sample_type()->set_unit_strindex(count_str);
      p->mutable_period_type()->set_type_strindex(cpu_str);
      p->mutable_period_type()->set_unit_strindex(ns_str);
      p->set_period(static_cast<int64_t>(options.period_ns));
      p->set_time_unix_nano(start);
      p->set_duration_nano(options.window_ns);
      char id[16];
      uint64_t a = random(), b = random();
      memcpy(id, &a, 8);
      memcpy(id + 8, &b, 8);
      p->set_profile_id(id, sizeof id);
      for (const ContinuousSample* s : in_window) {
        auto* sample = p->add_samples();
        sample->set_stack_index(stack_of(s->stack));
        sample->add_values(1);
        sample->add_timestamps_unix_nano(s->unix_ns);
      }
    }
  }
}

ContinuousProfiler::ContinuousProfiler(NewSampler new_sampler,
                                       std::function<ResourceInfo()> resource,
                                       ContinuousOptions options, Exported exported)
    : new_sampler_(std::move(new_sampler)),
      resource_(std::move(resource)),
      options_(options),
      exported_(std::move(exported)) {}

ContinuousProfiler::~ContinuousProfiler() { Stop(); }

bool ContinuousProfiler::Start(std::string* error) {
  sampler_ = new_sampler_(error);
  if (!sampler_) return false;
  started_ = true;
  thread_ = std::thread(&ContinuousProfiler::Run, this);
  return true;
}

std::shared_ptr<ProfilesRequest> ContinuousProfiler::Stop() {
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (!started_ || stopping_) return nullptr;
    stopping_ = true;
  }
  cv_.notify_all();
  if (thread_.joinable()) thread_.join();
  return std::move(last_);
}

void ContinuousProfiler::Run() {
  using Clock = std::chrono::steady_clock;
  const auto period = std::chrono::nanoseconds(options_.period_ns);
  const auto every = std::chrono::milliseconds(options_.export_ms);
  auto next = Clock::now();
  auto next_export = next + every;
  std::unique_lock<std::mutex> lock(mu_);
  while (!stopping_) {
    next += period;
    if (cv_.wait_until(lock, next, [this] { return stopping_; })) break;
    lock.unlock();
    Tick();
    auto now = Clock::now();
    if (now >= next_export) {
      next_export = std::max(next_export + every, now);
      size_t count = 0;
      auto request = Take(false, &count);
      if (request) exported_(std::move(request), count);
    }
    lock.lock();
    // Behind by more than a tick (a slow read, a stopped process): skip ahead.
    if (now > next + period) next = now;
  }
  lock.unlock();
  size_t count = 0;
  last_ = Take(true, &count);
  states_.Prune({});
}

void ContinuousProfiler::Tick() {
  if (!sampler_) return;
  threads_.clear();
  if (!sampler_->Threads(&threads_)) return;
  const uint64_t gc = sampler_->GcThread();
  const uint64_t now = UnixNs();
  seen_.clear();
  for (const auto& t : threads_) {
    seen_.push_back(t.native_id);
    // Only threads on a CPU: the profile is of CPU time, as eBPF's is.
    if (!states_.Running(t.native_id)) continue;
    frames_.clear();
    if (!sampler_->Stack(t.handle, &frames_)) continue;
    if (samples_.size() >= options_.max_samples) {
      dropped_++;
      continue;
    }
    Pseudo leaf = gc != 0 && t.native_id == gc ? Pseudo::kGarbageCollector
                  : frames_.empty()             ? Pseudo::kProgram
                                                : Pseudo::kNone;
    samples_.push_back(ContinuousSample{now, t.main ? 0 : t.native_id, Intern(frames_, leaf)});
  }
  states_.Prune(seen_);
}

uint32_t ContinuousProfiler::Intern(const std::vector<StackFrame>& frames, Pseudo leaf) {
  // The sampler's function ids become ours, copying each name once.
  key_.clear();
  key_.push_back(static_cast<char>(leaf));
  for (const StackFrame& f : frames) {
    auto [it, added] = function_ids_.emplace(f.function, functions_.size());
    if (added) functions_.push_back(sampler_->Function(f.function));
    uint32_t ours = it->second;
    int32_t line = f.line;
    key_.append(reinterpret_cast<const char*>(&ours), sizeof ours);
    key_.append(reinterpret_cast<const char*>(&line), sizeof line);
  }
  auto [it, added] = stack_ids_.emplace(key_, stacks_.size());
  if (added) {
    ContinuousStack s;
    s.leaf = leaf;
    s.frames.reserve(frames.size());
    for (const StackFrame& f : frames)
      s.frames.push_back(StackFrame{function_ids_[f.function], f.line});
    stacks_.push_back(std::move(s));
  }
  return it->second;
}

std::shared_ptr<ProfilesRequest> ContinuousProfiler::Take(bool all, size_t* count) {
  *count = 0;
  std::shared_ptr<ProfilesRequest> request;
  if (!samples_.empty()) {
    // The window under way waits for the next export, unless this is the last.
    const uint64_t cut = all ? UINT64_MAX : UnixNs() / options_.window_ns * options_.window_ns;
    std::vector<ContinuousSample> out, keep;
    for (const auto& s : samples_) (s.unix_ns < cut ? out : keep).push_back(s);
    if (!out.empty()) {
      request = std::make_shared<ProfilesRequest>();
      BuildProfiles(resource_(), options_, functions_, stacks_, out, request.get());
      *count = out.size();
    }
    samples_.swap(keep);
  }
  Compact();
  // A fresh sampler, with no names cached: the old one's addresses may name
  // other functions by now. Without one, sampling pauses until the next try.
  if (!all) {
    std::string error;
    sampler_.reset();
    sampler_ = new_sampler_(&error);
    function_ids_.clear();
  }
  return request;
}

void ContinuousProfiler::Compact() {
  std::vector<ProfileFunction> functions;
  std::vector<ContinuousStack> stacks;
  std::unordered_map<uint32_t, uint32_t> fn_map, stack_map;
  stack_ids_.clear();
  for (auto& s : samples_) {
    auto [it, added] = stack_map.emplace(s.stack, stacks.size());
    if (added) {
      ContinuousStack stack = stacks_[s.stack];
      for (StackFrame& f : stack.frames) {
        auto [fit, fadded] = fn_map.emplace(f.function, functions.size());
        if (fadded) functions.push_back(functions_[f.function]);
        f.function = fit->second;
      }
      stacks.push_back(std::move(stack));
    }
    s.stack = it->second;
  }
  // What the sampler's ids map to now points into the new table, or nowhere.
  std::unordered_map<uint32_t, uint32_t> ids;
  for (const auto& [theirs, ours] : function_ids_) {
    auto it = fn_map.find(ours);
    if (it != fn_map.end()) ids.emplace(theirs, it->second);
  }
  function_ids_.swap(ids);
  functions_.swap(functions);
  stacks_.swap(stacks);
  // The kept stacks are findable again by their frames.
  for (uint32_t i = 0; i < stacks_.size(); i++) {
    key_.clear();
    key_.push_back(static_cast<char>(stacks_[i].leaf));
    for (const StackFrame& f : stacks_[i].frames) {
      int32_t line = f.line;
      key_.append(reinterpret_cast<const char*>(&f.function), sizeof f.function);
      key_.append(reinterpret_cast<const char*>(&line), sizeof line);
    }
    stack_ids_.emplace(key_, i);
  }
}

}  // namespace nsolid
