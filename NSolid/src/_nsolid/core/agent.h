// The agent: its I/O thread (T1), the gRPC channel to the Console, the
// Command stream and every export.
//
// T1 never attaches a Python thread state. Whatever needs the interpreter
// (the package inventory, source code) goes to the Python worker (T2)
// through PythonBridge, and comes back to T1 as a posted task. A stuck GIL
// blocks T2, never T1.
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/channel.h"
#include "core/config.h"
#include "core/continuous.h"
#include "core/otlp.h"
#include "core/process.h"
#include "core/profile.h"

namespace grpcagent {
class PackagesBody;
}
namespace opentelemetry::proto::logs::v1 {
class LogRecord;
}
namespace opentelemetry::proto::trace::v1 {
class Span;
}

namespace nsolid {

// A thread that ran an asyncio loop, as T1 reads it without the GIL.
struct LoopThread {
  int slot = 0;
  uint64_t native_id = 0;
  uint64_t handle = 0;  // a StackSampler::Stack() handle
  bool main = false;
  uint64_t serial = 0;      // callbacks started on it
  uint64_t started_ns = 0;  // when the running one started (MonotonicNs); 0: none
};

// What the interpreter says about itself, read once at start with the GIL.
struct RuntimeInfo {
  std::string name = "cpython";
  std::string version;  // 3.13.1
  std::vector<std::string> flags;  // free-threaded, jit, debug
  std::string description;  // sys.version
  std::string exec_path;
  std::string main;
  std::map<std::string, std::string> versions;
  uint32_t pid = 0;
};

// What the agent needs from the interpreter. Packages() and SourceCode() run
// on T2, inside a job given to Post(); the rest from any thread, without the GIL.
class PythonBridge {
 public:
  virtual ~PythonBridge() = default;
  // Runs job on T2 with a thread state. False if Python takes no more work.
  virtual bool Post(std::function<void()> job) = 0;
  virtual bool Packages(grpcagent::PackagesBody* out, std::string* error) = 0;
  virtual bool SourceCode(const std::string& path, std::string* code, std::string* error) = 0;
  virtual void ReadGc(GcSample* out) = 0;
  virtual void ReadGil(GilSample* out) = 0;
  // Start-up phases: name -> when, on the monotonic clock in nanoseconds.
  virtual std::map<std::string, uint64_t> StartupMarks() = 0;
  // What one CPU profile reads stacks with, or null with the reason. Any thread.
  virtual std::unique_ptr<StackSampler> NewSampler(std::string* error) = 0;
  // Python's thread names by native id. On T2.
  virtual std::map<uint64_t, std::string> ThreadNames() = 0;
  // Live objects by type, as cpython.heapcensus JSON. On T2.
  virtual bool HeapCensus(uint32_t max_types, std::string* json, std::string* error) {
    *error = "no heap census here";
    return false;
  }
  // A heap snapshot of the object graph, in the .heapsnapshot layout; str
  // contents and dict keys that aren't identifiers redacted. On T2.
  virtual bool HeapSnapshot(bool redacted, std::string* json, std::string* error) {
    *error = "no heap snapshot here";
    return false;
  }
  // A heap window, on T2: cmd is heap_profile (tracemalloc's) or
  // heap_sampling (the allocator hook's, a sample every interval bytes on
  // average, depth frames deep; 0 leaves either to the agent). Start
  // returns 0, or the error code the reply carries (409: refused, as under
  // tracemalloc) and why. Stop returns what is still live as .heapprofile
  // JSON.
  virtual int HeapWindowStart(const std::string& cmd, uint64_t interval, uint32_t depth,
                              std::string* error) {
    *error = cmd + " isn't available here";
    return 404;
  }
  virtual bool HeapWindowStop(const std::string& cmd, std::string* json, std::string* error) {
    *error = cmd + " isn't available here";
    return false;
  }

  // asyncio's loops, from T1 without the GIL (py/loop.h).
  virtual void ReadLoops(std::vector<LoopThread>* out) {}
  // T1 reports callback serial on slot as blocked. True if it still runs,
  // and its end will come through TakeLoopUnblocked(); false if it ended.
  virtual bool MarkLoopReported(int slot, uint64_t serial) { return false; }
  // A reported callback's whole run, in ns, once it ended; else 0.
  virtual uint64_t TakeLoopUnblocked(int slot, uint64_t serial) { return 0; }
  // The main thread's loop: idle time and iterations, running totals.
  virtual void ReadLoopTotals(LoopSample* out) {}
  // From T1: asyncioTracking changed. Switches the timing on or off on T2.
  virtual void TrackLoops(bool on) {}
};

struct ExitInfo {
  int code = 0;
  std::string signal;  // SIGTERM, SIGINT...; empty for a normal exit
  std::string error_message;
  std::string error_stack;
};

struct AgentStatus {
  bool connected = false;  // the Command stream is open
  uint64_t sessions = 0;   // Command streams opened
  uint64_t commands = 0;
  uint64_t exports_ok = 0;
  uint64_t exports_failed = 0;
  uint64_t metrics_exports = 0;
  uint64_t logs_sent = 0;  // taken by the Console
  uint64_t logs_dropped = 0;  // with the queue full
  uint64_t spans_sent = 0;
  uint64_t spans_dropped = 0;
  uint64_t profiles_sent = 0;  // continuous profile exports the Console took
};

class Agent {
 public:
  // id is a new random one unless given: a parent process keeps its id
  // across a fork, while the child takes a new one.
  static std::unique_ptr<Agent> Create(Config config, RuntimeInfo runtime, PythonBridge* bridge,
                                       std::string* error, std::string id = "");
  const RuntimeInfo& runtime() const { return runtime_; }
  ~Agent();

  void Start();
  // Cancels every call and joins T1. Safe to call more than once.
  void Stop();
  // After Stop(): waits up to timeout_ms for a connection attempt still in
  // progress to end; whether none is. gRPC keeps an attempt going after its
  // channel is destroyed, and itself running with it, until the attempt
  // ends or times out (20 s).
  bool FinishConnecting(unsigned timeout_ms);

  const std::string& id() const { return id_; }
  Config config() const;
  bool Patch(const nsolid::Patch& patch, std::string* error);
  AgentStatus status() const;

  // Sends the exit event and waits up to timeout for the Console to take it;
  // whether it did. Call without the GIL.
  bool Exit(const ExitInfo& exit, std::chrono::milliseconds timeout);

  // Where crash records wait (core/crash.h): the ones a dead process left
  // there go to the Console once connected. Before Start().
  void set_crash_dir(std::string dir) { crash_dir_ = std::move(dir); }

  // Runs fn on T1. False once the agent is stopping.
  bool Post(std::function<void()> fn);

  // A log record or a span for the Console, from any thread. They leave in
  // batches, a fraction of a second after the first one waiting; while
  // kTelemetryCap wait, new ones are dropped and counted. scope is the OTLP
  // instrumentation scope: the logger's name, the tracer's.
  void AddLog(const std::string& scope, opentelemetry::proto::logs::v1::LogRecord&& record);
  void AddSpan(const std::string& scope, const std::string& scope_version,
               opentelemetry::proto::trace::v1::Span&& span);

 private:
  class CommandStream;
  struct Call;
  template <typename Resp>
  struct UnaryCall;
  template <typename Msg>
  struct StreamCall;
  struct Timer {
    uint64_t at_ns;
    uint64_t id;
    std::function<void()> fn;
  };

  Agent(Config config, RuntimeInfo runtime, PythonBridge* bridge, std::string id);

  void Loop();
  bool Connect(std::string* error);
  void OpenCommandStream();
  void OnStreamStarted();
  void OnStreamDone(int code, const std::string& message);
  void OnCommand(const void* request);  // a grpcagent::CommandRequest
  void OnConfigChanged();
  void ScheduleMetrics();
  void CollectMetrics();
  void SendMetrics();
  ResourceInfo Resource() const;
  void ScheduleTelemetry(bool now);
  void FlushTelemetry();
  void StartProfile(const std::string& request_id, const void* args);  // a grpcagent::ProfileArgs
  void OnProfileDone();
  void SendProfile(const std::map<uint64_t, std::string>& thread_names);
  // A heap census: taken on T2, sent from T1.
  void StartHeapCensus(const std::string& request_id, const void* args);  // a grpcagent::ProfileArgs
  // A heap snapshot: taken on T2, sent from T1.
  void StartHeapSnapshot(const std::string& request_id, const void* args);  // a grpcagent::ProfileArgs
  // Sends the error and returns true while assetsEnabled is off.
  bool RefuseAssets(const std::string& request_id, const std::string& cmd, uint64_t thread_id,
                    const std::string& metadata);
  // A heap profile or heap sampling: started on T2, stopped there once the
  // window ends, sent from T1.
  void StartHeapWindow(const std::string& request_id, const void* args,  // a grpcagent::ProfileArgs
                       const std::string& command);
  void StopHeapWindow(const std::string& request_id, const std::string& command,
                      const std::string& metadata, uint64_t start_unix_ms);
  bool& HeapWindowRunning(const std::string& command) {
    return command == "heap_profile" ? heap_profile_running_ : heap_sampling_running_;
  }
  // One Asset stream, data cut in chunks. format and metadata (a serialized
  // google.protobuf.Struct) go on the first message, the times on the last.
  void SendAsset(const std::string& request_id, const std::string& command, uint64_t thread_id,
                 const std::string& data, const std::string& format, const std::string& metadata,
                 uint64_t start_unix_ms, uint64_t end_unix_ms);
  // Continuous CPU profiling: on or off as contCpuProfile says, restarted
  // when contCpuProfileInterval changes.
  void UpdateContinuous();
  void SendContinuous(std::shared_ptr<ProfilesRequest> request, size_t samples);
  void SendAssetError(const std::string& request_id, const std::string& command,
                      uint64_t thread_id, int code, const std::string& message,
                      const std::string& metadata = "");

  // Long GIL holds: T1 reads the GIL every tick, without it.
  void ScheduleGilWatch();
  void WatchGil();
  // asyncio callbacks that run past blockedLoopThreshold.
  void ScheduleLoopWatch();
  void WatchLoops();
  // A blocked event: an event loop's, or a GIL hold. Its stack is the
  // thread's at handle, read with sampler; none if sampler is null.
  struct Blocked {
    int reason = 0;  // a grpcagent::BlockedReason
    int32_t thread_id = 0;
    uint64_t blocked_ms = 0;
    int32_t loop_id = 0;
    int32_t callbacks = 0;
    uint64_t gil_holder = 0;  // native id, with BLOCKED_REASON_GIL_HOLD
  };
  // frames from sampler, innermost first.
  void SendBlocked(const Blocked& b, StackSampler* sampler, const std::vector<StackFrame>& frames);
  void SendUnblocked(const Blocked& b);

  uint64_t AddTimer(uint64_t delay_ms, std::function<void()> fn);
  void CancelTimer(uint64_t id);
  void RunDueTimers();

  void ForgetCall(Call* call);
  void Track(Call* call);
  // On a grpc::ClientContext; as_agent: another agent's id, for its crash record.
  void AddMetadata(void* context, const std::string* as_agent = nullptr) const;
  void SendCrashRecords();

  const std::string id_;
  const RuntimeInfo runtime_;
  PythonBridge* const bridge_;
  HostInfo host_;
  const ChannelOptions channel_options_;

  mutable std::mutex config_mu_;
  Config config_;

  struct Impl;
  std::unique_ptr<Impl> impl_;
  std::thread thread_;

  // T1's own state.
  std::vector<Timer> timers_;
  uint64_t next_timer_id_ = 1;
  uint64_t metrics_timer_ = 0;
  uint64_t reconnect_timer_ = 0;
  uint64_t retry_interval_ms_ = 500;
  int auth_failures_ = 0;
  bool stopping_ = false;
  bool cq_shut_ = false;
  bool exited_ = false;
  bool crash_records_sent_ = false;  // T1's: the spool is done, or in flight
  int crash_records_sending_ = 0;
  std::string crash_dir_;
  CommandStream* stream_ = nullptr;
  std::vector<Call*> calls_;
  ProcessSample prev_sample_{};
  bool have_prev_ = false;
  uint64_t start_unix_ns_ = 0;
  uint64_t cur_interval_ = 0;
  std::string cur_endpoint_;
  // The CPU profile running, at most one.
  std::unique_ptr<CpuProfiler> profiler_;
  std::string profile_request_id_;
  uint64_t profile_thread_ = 0;
  std::string profile_metadata_;  // a serialized google.protobuf.Struct
  uint64_t profile_token_ = 0;
  // Python's names for the threads, as they were when the profile started.
  std::map<uint64_t, std::string> profile_names_;
  // A heap census given to T2 and not sent yet.
  bool census_running_ = false;
  bool snapshot_running_ = false;  // on T1
  bool heap_profile_running_ = false;
  bool heap_sampling_running_ = false;
  // The continuous profiler, while contCpuProfile is on.
  std::unique_ptr<ContinuousProfiler> continuous_;
  uint64_t continuous_interval_ = 0;
  bool continuous_warned_ = false;
  // The GIL watch: its own sampler, and the hold it is timing.
  uint64_t gil_timer_ = 0;
  std::unique_ptr<StackSampler> gil_sampler_;
  bool gil_unwatched_ = false;  // this interpreter's GIL can't be read
  struct GilHold {
    uint64_t since_ns = 0;  // first seen held while another thread waited; 0: none
    uint64_t switches = 0;
    uint64_t holder = 0;
    uint64_t native_id = 0;
    bool reported = false;
  };
  GilHold gil_hold_;
  // The loop watch. Per slot, the last callback looked at, and the one
  // reported as blocked whose end is still to come.
  uint64_t loop_timer_ = 0;
  bool loops_tracked_ = true;
  std::unique_ptr<StackSampler> loop_sampler_;
  std::vector<LoopThread> loop_threads_;
  std::map<int, uint64_t> loop_seen_;
  struct LoopReport {
    uint64_t serial;
    Blocked event;
  };
  std::map<int, LoopReport> loop_reports_;
  LoopSample prev_loop_{};
  uint64_t prev_loop_ns_ = 0;

  // Posted tasks.
  std::mutex post_mu_;
  std::vector<std::function<void()>> posted_;
  bool wake_pending_ = false;
  bool closed_ = false;

  std::atomic<bool> connected_{false};
  std::atomic<uint64_t> sessions_{0}, commands_{0}, exports_ok_{0}, exports_failed_{0},
      metrics_exports_{0}, logs_sent_{0}, logs_dropped_{0}, spans_sent_{0}, spans_dropped_{0},
      profiles_sent_{0};
  std::once_flag stop_once_;
};

std::string NewAgentId();

}  // namespace nsolid
