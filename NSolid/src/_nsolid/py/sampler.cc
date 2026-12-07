#include "py/sampler.h"

#include <algorithm>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "py/gc.h"
#include "py/unwind.h"

namespace nsolid::py {

namespace {

constexpr int kMaxThreads = 1024;
// Deeper stacks keep their innermost frames.
constexpr int kMaxFrames = 512;

std::mutex mu;
bool ready = false;
std::string not_ready = "the profiler isn't ready";

struct Key {
  uint64_t qualname, filename, linetable;
  int32_t first_line;
  bool operator==(const Key& o) const {
    return qualname == o.qualname && filename == o.filename && linetable == o.linetable &&
           first_line == o.first_line;
  }
};

struct KeyHash {
  size_t operator()(const Key& k) const {
    uint64_t h = k.qualname * 0x9E3779B97F4A7C15ull;
    h ^= k.filename + 0x7F4A7C159E3779B9ull + (h << 6) + (h >> 2);
    h ^= k.linetable + (h << 6) + (h >> 2);
    h ^= static_cast<uint64_t>(k.first_line) + (h << 6) + (h >> 2);
    return static_cast<size_t>(h);
  }
};

class Sampler : public StackSampler {
 public:
  explicit Sampler(uint64_t skip)
      : skip_(skip),
        threads_(kMaxThreads),
        frames_(kMaxFrames),
        scratch_(nsolid_unwind_scratch_size(kMaxFrames)),
        buf_(16 * 1024) {}

  bool Threads(std::vector<Thread>* out) override {
    int n = nsolid_unwind_threads(threads_.data(), kMaxThreads);
    if (n < 0) return false;
    for (int i = 0; i < n; i++) {
      const nsolid_pythread& t = threads_[i];
      if (skip_ != 0 && t.native_id == skip_) continue;
      out->push_back(Thread{t.native_id, t.tstate, t.main != 0});
    }
    return true;
  }

  bool Stack(uint64_t handle, std::vector<StackFrame>* out) override {
    int n = nsolid_unwind_stack(handle, frames_.data(), kMaxFrames, scratch_.data());
    if (n < 0) return false;
    for (int i = 0; i < n; i++) {
      uint32_t id;
      // A name that won't read means the frame changed under the walk.
      if (!Intern(frames_[i], &id)) return false;
      int line = LineForInstruction(tables_[id], functions_[id].first_line, frames_[i].addrq);
      out->push_back(StackFrame{id, line});
    }
    return true;
  }

  const ProfileFunction& Function(uint32_t id) const override { return functions_[id]; }

  uint64_t GcThread() override { return py::GcThread(); }

  bool ReadGil(Gil* out) override {
    nsolid_gil g;
    if (nsolid_unwind_gil(&g) != 0) return false;
    out->locked = g.locked != 0;
    out->requested = g.requested != 0;
    out->switches = g.switches;
    out->holder = g.holder;
    out->holder_native_id = g.holder != 0 ? nsolid_unwind_native_id(g.holder) : 0;
    return true;
  }

 private:
  bool Intern(const nsolid_pyframe& f, uint32_t* id) {
    Key key{f.qualname, f.filename, f.linetable, f.firstlineno};
    auto it = ids_.find(key);
    if (it != ids_.end()) {
      *id = it->second;
      return true;
    }
    ProfileFunction fn;
    fn.first_line = f.firstlineno;
    if (!Str(f.qualname, &fn.name) || !Str(f.filename, &fn.file)) return false;
    std::string table;
    int64_t size = nsolid_unwind_bytes(f.linetable, buf_.data(), buf_.size());
    if (size > static_cast<int64_t>(buf_.size())) {
      buf_.resize(static_cast<size_t>(size));
      size = nsolid_unwind_bytes(f.linetable, buf_.data(), buf_.size());
    }
    // Without its table a function's lines read unknown.
    if (size > 0) table.assign(buf_.data(), static_cast<size_t>(size));
    *id = static_cast<uint32_t>(functions_.size());
    functions_.push_back(std::move(fn));
    tables_.push_back(std::move(table));
    ids_.emplace(key, *id);
    return true;
  }

  bool Str(uint64_t str, std::string* out) {
    int64_t n = nsolid_unwind_str(str, buf_.data(), buf_.size());
    if (n < 0) return false;
    out->assign(buf_.data(), std::min(static_cast<size_t>(n), buf_.size()));
    return true;
  }

  const uint64_t skip_;
  std::vector<nsolid_pythread> threads_;
  std::vector<nsolid_pyframe> frames_;
  std::vector<char> scratch_;
  std::vector<char> buf_;
  std::unordered_map<Key, uint32_t, KeyHash> ids_;
  std::vector<ProfileFunction> functions_;
  std::vector<std::string> tables_;
};

}  // namespace

bool InitSampler(std::string* error) {
  char why[256] = {0};
  bool ok = nsolid_unwind_init(why, sizeof why) == 0;
  std::lock_guard<std::mutex> lock(mu);
  ready = ok;
  not_ready = ok ? "" : why;
  if (!ok) *error = not_ready;
  return ok;
}

std::unique_ptr<StackSampler> NewSampler(uint64_t skip_native_id, std::string* error) {
  {
    std::lock_guard<std::mutex> lock(mu);
    if (!ready) {
      *error = not_ready;
      return nullptr;
    }
  }
  return std::make_unique<Sampler>(skip_native_id);
}

}  // namespace nsolid::py
