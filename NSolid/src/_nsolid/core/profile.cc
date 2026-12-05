#include "core/profile.h"

#include <fcntl.h>
#include <unistd.h>

#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstring>

#include "core/process.h"

namespace nsolid {

namespace {

// Node keys that aren't a function id.
constexpr int64_t kRootKey = -1;
constexpr int64_t kProgramKey = -2;
constexpr int64_t kIdleKey = -3;
constexpr int64_t kGcKey = -4;
constexpr int64_t kThreadKey = -5;

// Location table entries (CPython's Objects/locations.md).
constexpr int kNoColumns = 13;
constexpr int kLong = 14;
constexpr int kNone = 15;
constexpr int kOneLine1 = 11;
constexpr int kOneLine2 = 12;

int SignedVarint(const uint8_t* p, const uint8_t* end) {
  if (p >= end) return 0;
  unsigned int read = *p++;
  unsigned int val = read & 63;
  unsigned int shift = 0;
  while ((read & 64) && p < end && shift < 24) {
    read = *p++;
    shift += 6;
    val |= (read & 63) << shift;
  }
  return (val & 1) ? -static_cast<int>(val >> 1) : static_cast<int>(val >> 1);
}

void Escape(std::string* out, const std::string& s) {
  out->push_back('"');
  for (unsigned char c : s) {
    switch (c) {
      case '"':
        out->append("\\\"");
        break;
      case '\\':
        out->append("\\\\");
        break;
      case '\n':
        out->append("\\n");
        break;
      case '\r':
        out->append("\\r");
        break;
      case '\t':
        out->append("\\t");
        break;
      default:
        if (c < 0x20) {
          char buf[8];
          snprintf(buf, sizeof buf, "\\u%04x", c);
          out->append(buf);
        } else {
          out->push_back(static_cast<char>(c));
        }
    }
  }
  out->push_back('"');
}

void Number(std::string* out, int64_t n) { out->append(std::to_string(n)); }

}  // namespace

int LineForInstruction(const std::string& table, int first_line, int addrq) {
  return LineForInstruction(reinterpret_cast<const uint8_t*>(table.data()), table.size(),
                            first_line, addrq);
}

int LineForInstruction(const uint8_t* table, size_t size, int first_line, int addrq) {
  if (addrq < 0) return first_line;
  const uint8_t* p = table;
  const uint8_t* end = p + size;
  int line = first_line;
  int64_t start = 0;
  while (p < end) {
    if ((*p & 0x80) == 0) {  // not an entry's first byte: find the next one
      p++;
      continue;
    }
    int code = (*p >> 3) & 15;
    int length = (*p & 7) + 1;
    if (code == kNoColumns || code == kLong)
      line += SignedVarint(p + 1, end);
    else if (code == kOneLine1)
      line += 1;
    else if (code == kOneLine2)
      line += 2;
    if (addrq < start + length) return code == kNone || line < 0 ? 0 : line;
    start += length;
    do p++;
    while (p < end && (*p & 0x80) == 0);
  }
  return 0;
}

ThreadStates::~ThreadStates() { Prune({}); }

bool ThreadStates::Running(uint64_t native_id) {
#ifdef __linux__
  int fd;
  auto it = fds_.find(native_id);
  if (it != fds_.end()) {
    fd = it->second;
  } else {
    char path[64];
    snprintf(path, sizeof path, "/proc/self/task/%" PRIu64 "/stat", native_id);
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    fds_.emplace(native_id, fd);
  }
  char buf[512];
  ssize_t n = pread(fd, buf, sizeof buf - 1, 0);
  if (n <= 0) {  // the thread ended; its id may come back as another
    close(fd);
    fds_.erase(native_id);
    return false;
  }
  buf[n] = '\0';
  // "tid (comm) S ...": comm may hold anything, so from the last ')'.
  const char* paren = strrchr(buf, ')');
  return paren != nullptr && paren[1] == ' ' && paren[2] == 'R';
#else
  return true;
#endif
}

void ThreadStates::Prune(const std::vector<uint64_t>& keep) {
  for (auto it = fds_.begin(); it != fds_.end();) {
    bool kept = false;
    for (uint64_t k : keep) kept = kept || k == it->first;
    if (kept) {
      ++it;
    } else {
      close(it->second);
      it = fds_.erase(it);
    }
  }
}

CpuProfileBuilder::CpuProfileBuilder(const StackSampler* sampler, bool split_threads)
    : sampler_(sampler), split_threads_(split_threads) {
  nodes_.emplace_back(kRootKey);
  index_.emplace_back();
}

uint32_t CpuProfileBuilder::Child(uint32_t parent, int64_t key, uint64_t thread) {
  auto found = index_[parent].find(key);
  if (found != index_[parent].end()) return found->second;
  auto id = static_cast<uint32_t>(nodes_.size());
  nodes_.emplace_back(key, thread);
  index_.emplace_back();
  nodes_[parent].children.push_back(id);
  index_[parent].emplace(key, id);
  return id;
}

void CpuProfileBuilder::Add(uint64_t delta_us, uint64_t native_id, bool main,
                            const std::vector<StackFrame>& frames, Pseudo leaf) {
  uint32_t at = 0;
  if (leaf == Pseudo::kIdle) {
    at = Child(0, kIdleKey);
  } else {
    if (split_threads_ && !main) {
      auto it = thread_nodes_.find(native_id);
      if (it == thread_nodes_.end()) {
        auto id = static_cast<uint32_t>(nodes_.size());
        nodes_.emplace_back(kThreadKey, native_id);
        index_.emplace_back();
        nodes_[0].children.push_back(id);
        it = thread_nodes_.emplace(native_id, id).first;
      }
      at = it->second;
    }
    for (auto f = frames.rbegin(); f != frames.rend(); ++f) at = Child(at, f->function);
    if (leaf == Pseudo::kGarbageCollector) {
      at = Child(at, kGcKey);
    } else if (leaf == Pseudo::kProgram || frames.empty()) {
      at = Child(at, kProgramKey);
    } else if (frames.front().line > 0) {
      nodes_[at].lines[frames.front().line]++;
    }
  }
  nodes_[at].hits++;
  samples_.push_back(at);
  deltas_.push_back(delta_us);
}

std::vector<uint64_t> CpuProfileBuilder::SplitThreads() const {
  std::vector<uint64_t> out;
  for (const auto& [id, node] : thread_nodes_) out.push_back(id);
  return out;
}

std::string CpuProfileBuilder::Json(uint64_t start_us, uint64_t end_us,
                                    const std::map<uint64_t, std::string>& thread_names) const {
  std::unordered_map<std::string, int> scripts;
  std::string out;
  out.reserve(nodes_.size() * 160 + samples_.size() * 12);
  out.append("{\"nodes\":[");
  for (size_t i = 0; i < nodes_.size(); i++) {
    const Node& n = nodes_[i];
    std::string name, url;
    int line = -1;
    int script = 0;
    switch (n.key) {
      case kRootKey:
        name = "(root)";
        break;
      case kProgramKey:
        name = "(program)";
        break;
      case kIdleKey:
        name = "(idle)";
        break;
      case kGcKey:
        name = "(garbage collector)";
        break;
      case kThreadKey: {
        auto it = thread_names.find(n.thread);
        name = "(thread: " + (it != thread_names.end() ? it->second : std::to_string(n.thread)) +
               ")";
        break;
      }
      default: {
        const ProfileFunction& f = sampler_->Function(static_cast<uint32_t>(n.key));
        name = f.name;
        url = f.file;
        line = f.first_line > 0 ? f.first_line - 1 : 0;
        script = scripts.emplace(url, static_cast<int>(scripts.size()) + 1).first->second;
      }
    }
    if (i > 0) out.push_back(',');
    out.append("{\"id\":");
    Number(&out, static_cast<int64_t>(i) + 1);
    out.append(",\"callFrame\":{\"functionName\":");
    Escape(&out, name);
    out.append(",\"scriptId\":\"");
    Number(&out, script);
    out.append("\",\"url\":");
    Escape(&out, url);
    out.append(",\"lineNumber\":");
    Number(&out, line);
    out.append(",\"columnNumber\":-1},\"hitCount\":");
    Number(&out, n.hits);
    if (!n.children.empty()) {
      out.append(",\"children\":[");
      for (size_t c = 0; c < n.children.size(); c++) {
        if (c > 0) out.push_back(',');
        Number(&out, static_cast<int64_t>(n.children[c]) + 1);
      }
      out.push_back(']');
    }
    if (!n.lines.empty()) {
      out.append(",\"positionTicks\":[");
      bool first = true;
      for (const auto& [l, ticks] : n.lines) {
        if (!first) out.push_back(',');
        first = false;
        out.append("{\"line\":");
        Number(&out, l);
        out.append(",\"ticks\":");
        Number(&out, ticks);
        out.push_back('}');
      }
      out.push_back(']');
    }
    out.push_back('}');
  }
  out.append("],\"startTime\":");
  Number(&out, static_cast<int64_t>(start_us));
  out.append(",\"endTime\":");
  Number(&out, static_cast<int64_t>(end_us));
  out.append(",\"samples\":[");
  for (size_t i = 0; i < samples_.size(); i++) {
    if (i > 0) out.push_back(',');
    Number(&out, static_cast<int64_t>(samples_[i]) + 1);
  }
  out.append("],\"timeDeltas\":[");
  for (size_t i = 0; i < deltas_.size(); i++) {
    if (i > 0) out.push_back(',');
    Number(&out, static_cast<int64_t>(deltas_[i]));
  }
  out.append("]}");
  return out;
}

CpuProfiler::CpuProfiler(std::unique_ptr<StackSampler> sampler, ProfileOptions options)
    : sampler_(std::move(sampler)),
      options_(options),
      builder_(sampler_.get(), options.thread_id == 0) {}

CpuProfiler::~CpuProfiler() { Stop(); }

bool CpuProfiler::Start(std::function<void()> done) {
  if (options_.thread_id != 0) {
    if (!sampler_->Threads(&threads_)) return false;
    bool found = false;
    for (const auto& t : threads_) found = found || t.native_id == options_.thread_id;
    if (!found) return false;
  }
  start_us_ = MonotonicNs() / 1000;
  start_unix_ms_ = UnixNs() / 1000000;
  thread_ = std::thread(&CpuProfiler::Run, this, std::move(done));
  return true;
}

void CpuProfiler::Stop() {
  {
    std::lock_guard<std::mutex> lock(mu_);
    stopping_ = true;
  }
  cv_.notify_all();
  if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id()) thread_.join();
}

void CpuProfiler::Run(std::function<void()> done) {
  using Clock = std::chrono::steady_clock;
  const auto interval = std::chrono::microseconds(options_.interval_us);
  const auto start = Clock::now();
  const auto end = start + std::chrono::milliseconds(options_.duration_ms);
  auto next = start;
  uint64_t last_us = start_us_;
  std::unique_lock<std::mutex> lock(mu_);
  while (!stopping_ && !thread_gone_) {
    next += interval;
    if (next > end) {
      cv_.wait_until(lock, end, [this] { return stopping_; });
      break;
    }
    if (cv_.wait_until(lock, next, [this] { return stopping_; })) break;
    lock.unlock();
    uint64_t now_us = MonotonicNs() / 1000;
    // A tick that read nothing leaves its time to the next sample.
    if (Tick(now_us - last_us)) last_us = now_us;
    lock.lock();
    // Behind by more than a tick (a slow read, a stopped process): skip ahead.
    auto now = Clock::now();
    if (now > next + interval) next = now;
  }
  lock.unlock();
  end_us_ = MonotonicNs() / 1000;
  end_unix_ms_ = UnixNs() / 1000000;
  states_.Prune({});
  done();
}

bool CpuProfiler::Tick(uint64_t delta_us) {
  threads_.clear();
  if (!sampler_->Threads(&threads_)) return false;
  const uint64_t gc = sampler_->GcThread();
  bool added = false, unread = false;
  seen_.clear();
  for (const auto& t : threads_) {
    if (options_.thread_id != 0 && t.native_id != options_.thread_id) continue;
    seen_.push_back(t.native_id);
    if (!states_.Running(t.native_id)) continue;
    frames_.clear();
    if (!sampler_->Stack(t.handle, &frames_)) {
      unread = true;
      continue;
    }
    Pseudo leaf = gc != 0 && t.native_id == gc ? Pseudo::kGarbageCollector
                  : frames_.empty()             ? Pseudo::kProgram
                                                : Pseudo::kNone;
    builder_.Add(added ? 0 : delta_us, t.native_id, t.main, frames_, leaf);
    added = true;
  }
  states_.Prune(seen_);
  if (options_.thread_id != 0 && seen_.empty()) {
    thread_gone_ = true;
    return false;
  }
  if (added) return true;
  if (unread) return false;
  builder_.Add(delta_us, 0, false, {}, Pseudo::kIdle);
  return true;
}

std::string CpuProfiler::Json(const std::map<uint64_t, std::string>& thread_names) const {
  return builder_.Json(start_us_, end_us_, thread_names);
}

}  // namespace nsolid
