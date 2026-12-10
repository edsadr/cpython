#include "core/agent.h"

#include <grpcpp/alarm.h>
#include <grpcpp/grpcpp.h>

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <fstream>
#include <random>
#include <sstream>

#include "core/channel.h"
#include "core/crash.h"
#include "core/log.h"
#include "nsolid_service.grpc.pb.h"
#include "opentelemetry/proto/collector/logs/v1/logs_service.grpc.pb.h"
#include "opentelemetry/proto/collector/metrics/v1/metrics_service.grpc.pb.h"
#include "opentelemetry/proto/collector/profiles/v1development/profiles_service.grpc.pb.h"
#include "opentelemetry/proto/collector/trace/v1/trace_service.grpc.pb.h"

namespace nsolid {

namespace ga = grpcagent;
namespace otlp_metrics = opentelemetry::proto::collector::metrics::v1;
namespace otlp_logs = opentelemetry::proto::collector::logs::v1;
namespace otlp_trace = opentelemetry::proto::collector::trace::v1;
namespace otlp_profiles = opentelemetry::proto::collector::profiles::v1development;
using opentelemetry::proto::logs::v1::LogRecord;
using opentelemetry::proto::trace::v1::Span;

namespace {

// After this many UNAUTHENTICATED endings in a row the agent gives up, as
// N|Solid's agent does.
constexpr int kMaxAuthFailures = 20;
constexpr uint64_t kRetryInitialMs = 500;
constexpr uint64_t kRetryMaxMs = 60000;
constexpr auto kExportDeadline = std::chrono::seconds(30);
// Assets go in messages well under gRPC's usual 4 MiB.
constexpr size_t kAssetChunk = 64 * 1024;
// A CPU profile without a duration runs this long; none runs longer than an hour.
constexpr uint64_t kProfileDefaultMs = 10000;
constexpr uint64_t kProfileMaxMs = 3600000;
// How long a profile waits for Python's thread names before it goes without.
constexpr uint64_t kThreadNamesWaitMs = 1000;
// Log records and spans: sent this long after the first one waiting, or at
// once with a batch's worth; at most this many wait.
constexpr uint64_t kTelemetryDelayMs = 200;
constexpr size_t kTelemetryBatch = 512;
constexpr size_t kTelemetryCap = 4096;

// A pending operation on the completion queue; the tag is the object.
struct Op {
  virtual ~Op() = default;
  virtual void Done(bool ok) = 0;
};

struct FnOp : Op {
  std::function<void(bool)> fn;
  void Done(bool ok) override { fn(ok); }
};

void Now(ga::Time* t) {
  uint64_t ns = UnixNs();
  t->set_seconds(ns / 1000000000ull);
  t->set_nanoseconds(ns % 1000000000ull);
}

void Common(ga::CommonResponse* c, const std::string& request_id, const std::string& command) {
  c->set_requestid(request_id);
  c->set_command(command);
  Now(c->mutable_recorded());
}

gpr_timespec After(uint64_t ms) {
  return gpr_time_add(gpr_now(GPR_CLOCK_MONOTONIC),
                      gpr_time_from_millis(static_cast<int64_t>(ms), GPR_TIMESPAN));
}

}  // namespace

std::string NewAgentId() {
  std::random_device rd;
  std::uniform_int_distribution<int> nibble(0, 15);
  std::string id(40, '0');
  for (auto& ch : id) ch = "0123456789abcdef"[nibble(rd)];
  return id;
}

struct Agent::Impl {
  grpc::CompletionQueue cq;
  std::shared_ptr<grpc::Channel> channel;
  std::unique_ptr<ga::NSolidService::Stub> nsolid;
  std::unique_ptr<otlp_metrics::MetricsService::Stub> metrics;
  std::unique_ptr<otlp_logs::LogsService::Stub> logs;
  std::unique_ptr<otlp_trace::TraceService::Stub> traces;
  std::unique_ptr<otlp_profiles::ProfilesService::Stub> profiles;
  Endpoint endpoint;
  grpc::Alarm wake;
  FnOp wake_op;
  opentelemetry::proto::metrics::v1::ResourceMetrics last_metrics;
  bool have_metrics = false;

  // Log records and spans waiting for T1, from any thread.
  struct PendingLog {
    std::string scope;
    LogRecord record;
  };
  struct PendingSpan {
    std::string scope, scope_version;
    Span span;
  };
  std::mutex telemetry_mu;
  std::vector<PendingLog> logs_waiting;
  std::vector<PendingSpan> spans_waiting;
  bool flush_scheduled = false;  // a flush is posted or on a timer
  bool flush_now = false;        // one is posted to run at once
};

// Every RPC but the Command stream: tracked, so Stop() can cancel it.
struct Agent::Call : Op {
  explicit Call(Agent* a, const std::string* as_agent = nullptr) : agent(a) {
    a->AddMetadata(&ctx, as_agent);
    ctx.set_deadline(std::chrono::system_clock::now() + kExportDeadline);
  }
  Agent* agent;
  grpc::ClientContext ctx;
  grpc::Status status;
};

template <typename Resp>
struct Agent::UnaryCall : Agent::Call {
  using Call::Call;
  Resp resp;
  std::unique_ptr<grpc::ClientAsyncResponseReader<Resp>> rpc;
  std::function<void(const grpc::Status&)> done;
  void Done(bool ok) override {
    if (status.ok()) {
      agent->exports_ok_++;
    } else {
      agent->exports_failed_++;
      Debug("export failed: %d %s", static_cast<int>(status.error_code()),
            status.error_message().c_str());
    }
    if (done) done(status);
    agent->ForgetCall(this);
    delete this;
  }
};

// A client stream: every message written in turn, then the reply.
template <typename Msg>
struct Agent::StreamCall : Agent::Call {
  using Call::Call;
  enum class State { kStarting, kWriting, kClosing, kFinishing } state = State::kStarting;
  ga::EventResponse resp;
  std::unique_ptr<grpc::ClientAsyncWriter<Msg>> rpc;
  std::vector<Msg> messages;
  size_t next = 0;
  std::function<void(const grpc::Status&)> done;

  void Done(bool ok) override {
    switch (state) {
      case State::kStarting:
      case State::kWriting:
        if (ok && next < messages.size()) {
          state = State::kWriting;
          rpc->Write(messages[next++], this);
          return;
        }
        if (ok) {
          state = State::kClosing;
          rpc->WritesDone(this);
          return;
        }
        [[fallthrough]];
      case State::kClosing:
        state = State::kFinishing;
        rpc->Finish(&status, this);
        return;
      case State::kFinishing:
        if (status.ok()) {
          agent->exports_ok_++;
        } else {
          agent->exports_failed_++;
          Debug("stream export failed: %d %s", static_cast<int>(status.error_code()),
                status.error_message().c_str());
        }
        if (done) done(status);
        agent->ForgetCall(this);
        delete this;
        return;
    }
  }
};

class Agent::CommandStream {
 public:
  explicit CommandStream(Agent* agent) : a_(agent) {
    agent->AddMetadata(&ctx_);
    start_op_.fn = [this](bool ok) { OnStarted(ok); };
    read_op_.fn = [this](bool ok) { OnRead(ok); };
    write_op_.fn = [this](bool ok) { OnWritten(ok); };
    finish_op_.fn = [this](bool ok) { OnFinished(); };
  }

  void Start() {
    rw_ = a_->impl_->nsolid->PrepareAsyncCommand(&ctx_, &a_->impl_->cq);
    rw_->StartCall(&start_op_);
  }

  void Cancel() { ctx_.TryCancel(); }
  uint64_t established_ns() const { return established_ns_; }

 private:
  void OnStarted(bool ok) {
    if (!ok) return Finish();
    Read();
  }

  void Read() { rw_->Read(&incoming_, &read_op_); }

  void OnRead(bool ok) {
    if (!ok) return Finish();
    if (established_ns_ == 0) {
      // The first command proves the stream is live: N|Solid resets its
      // reconnect state here, not when the call starts.
      established_ns_ = MonotonicNs();
      a_->OnStreamStarted();
    }
    ga::CommandRequest request;
    request.Swap(&incoming_);
    acks_++;
    MaybeWrite();
    if (!a_->stopping_) a_->OnCommand(&request);
    Read();
  }

  // Each command is acknowledged with an empty CommandResponse.
  void MaybeWrite() {
    if (writing_ || acks_ == 0 || finishing_) return;
    writing_ = true;
    acks_--;
    rw_->Write(ack_, &write_op_);
  }

  void OnWritten(bool ok) {
    writing_ = false;
    if (finishing_) return DoFinish();
    if (ok) MaybeWrite();
  }

  // Called once the stream can't be read any more.
  void Finish() {
    if (finishing_) return;
    finishing_ = true;
    if (!writing_) DoFinish();
  }

  void DoFinish() {
    if (a_->cq_shut_) return OnFinished();
    rw_->Finish(&status_, &finish_op_);
  }

  void OnFinished() {
    // The agent deletes this stream.
    a_->OnStreamDone(static_cast<int>(status_.error_code()), status_.error_message());
  }

  Agent* a_;
  grpc::ClientContext ctx_;
  std::unique_ptr<grpc::ClientAsyncReaderWriter<ga::CommandResponse, ga::CommandRequest>> rw_;
  ga::CommandRequest incoming_;
  ga::CommandResponse ack_;
  int acks_ = 0;
  bool writing_ = false;
  bool finishing_ = false;
  grpc::Status status_;
  uint64_t established_ns_ = 0;
  FnOp start_op_, read_op_, write_op_, finish_op_;
};

std::unique_ptr<Agent> Agent::Create(Config config, RuntimeInfo runtime, PythonBridge* bridge,
                                     std::string* error, std::string id) {
  Endpoint endpoint;
  if (!ResolveEndpoint(config, &endpoint, error)) return nullptr;
  if (id.empty()) id = NewAgentId();
  std::unique_ptr<Agent> agent(
      new Agent(std::move(config), std::move(runtime), bridge, std::move(id)));
  return agent;
}

Agent::Agent(Config config, RuntimeInfo runtime, PythonBridge* bridge, std::string id)
    : id_(std::move(id)),
      runtime_(std::move(runtime)),
      bridge_(bridge),
      host_(ReadHostInfo()),
      channel_options_(ReadChannelOptions(config, "nsolid-python/" NSOLID_AGENT_VERSION)),
      config_(std::move(config)),
      impl_(new Impl) {
  impl_->wake_op.fn = [this](bool) {
    std::vector<std::function<void()>> tasks;
    {
      std::lock_guard<std::mutex> lock(post_mu_);
      wake_pending_ = false;
      tasks.swap(posted_);
    }
    for (auto& t : tasks) t();
  };
  start_unix_ns_ = host_.process_start_ms * 1000000ull;
  // nsolid._loops reads the setting itself when asyncio comes in.
  loops_tracked_ = config_.asyncio_tracking;
}

Agent::~Agent() { Stop(); }

void Agent::Start() {
  thread_ = std::thread([this] { Loop(); });
}

void Agent::Stop() {
  std::call_once(stop_once_, [this] {
    if (!thread_.joinable()) return;
    Post([this] {
      stopping_ = true;
      CancelTimer(metrics_timer_);
      CancelTimer(reconnect_timer_);
      CancelTimer(gil_timer_);
      CancelTimer(loop_timer_);
      // Its thread ends here; its profile is never sent.
      if (profiler_) profiler_->Stop();
      profiler_.reset();
      // So do the continuous profiler's, and the samples it holds.
      if (continuous_) continuous_->Stop();
      continuous_.reset();
      if (stream_ != nullptr) stream_->Cancel();
      for (Call* c : calls_) c->ctx.TryCancel();
      std::lock_guard<std::mutex> lock(post_mu_);
      closed_ = true;
    });
    thread_.join();
  });
}

bool Agent::FinishConnecting(unsigned timeout_ms) {
  if (impl_->channel == nullptr) return true;
  const auto deadline = std::chrono::system_clock::now() + std::chrono::milliseconds(timeout_ms);
  grpc_connectivity_state state = impl_->channel->GetState(false);
  while (state == GRPC_CHANNEL_CONNECTING) {
    if (!impl_->channel->WaitForStateChange(state, deadline)) return false;
    state = impl_->channel->GetState(false);
  }
  return true;
}

bool Agent::Post(std::function<void()> fn) {
  std::lock_guard<std::mutex> lock(post_mu_);
  if (closed_) return false;
  posted_.push_back(std::move(fn));
  if (!wake_pending_) {
    wake_pending_ = true;
    impl_->wake.Set(&impl_->cq, gpr_now(GPR_CLOCK_MONOTONIC), &impl_->wake_op);
  }
  return true;
}

Config Agent::config() const {
  std::lock_guard<std::mutex> lock(config_mu_);
  return config_;
}

bool Agent::Patch(const nsolid::Patch& patch, std::string* error) {
  {
    std::lock_guard<std::mutex> lock(config_mu_);
    Config next = config_;
    if (!ApplyPatch(&next, patch, error)) return false;
    Endpoint endpoint;
    if (!ResolveEndpoint(next, &endpoint, error)) return false;
    config_ = std::move(next);
  }
  Post([this] { OnConfigChanged(); });
  return true;
}

AgentStatus Agent::status() const {
  AgentStatus s;
  s.connected = connected_;
  s.sessions = sessions_;
  s.commands = commands_;
  s.exports_ok = exports_ok_;
  s.exports_failed = exports_failed_;
  s.metrics_exports = metrics_exports_;
  s.logs_sent = logs_sent_;
  s.logs_dropped = logs_dropped_;
  s.spans_sent = spans_sent_;
  s.spans_dropped = spans_dropped_;
  s.profiles_sent = profiles_sent_;
  return s;
}

void Agent::AddMetadata(void* context, const std::string* as_agent) const {
  auto* ctx = static_cast<grpc::ClientContext*>(context);
  ctx->AddMetadata("nsolid-agent-id", as_agent != nullptr ? *as_agent : id_);
  ctx->AddMetadata("nsolid-version",
                   runtime_.name + "-v" + runtime_.version + "-nsolid-v" NSOLID_AGENT_VERSION);
  if (!impl_->endpoint.saas.empty()) ctx->AddMetadata("nsolid-saas", impl_->endpoint.saas);
}

void Agent::Track(Call* call) { calls_.push_back(call); }

void Agent::ForgetCall(Call* call) {
  calls_.erase(std::remove(calls_.begin(), calls_.end(), call), calls_.end());
}

uint64_t Agent::AddTimer(uint64_t delay_ms, std::function<void()> fn) {
  uint64_t id = next_timer_id_++;
  timers_.push_back({MonotonicNs() + delay_ms * 1000000ull, id, std::move(fn)});
  return id;
}

void Agent::CancelTimer(uint64_t id) {
  if (id == 0) return;
  timers_.erase(std::remove_if(timers_.begin(), timers_.end(),
                               [id](const Timer& t) { return t.id == id; }),
                timers_.end());
}

void Agent::RunDueTimers() {
  uint64_t now = MonotonicNs();
  std::vector<Timer> due;
  for (auto it = timers_.begin(); it != timers_.end();) {
    if (it->at_ns <= now) {
      due.push_back(std::move(*it));
      it = timers_.erase(it);
    } else {
      ++it;
    }
  }
  for (auto& t : due) t.fn();
}

bool Agent::Connect(std::string* error) {
  Config cfg = config();
  Endpoint endpoint;
  if (!ResolveEndpoint(cfg, &endpoint, error)) return false;
  impl_->endpoint = endpoint;
  impl_->channel = MakeChannel(endpoint, cfg, channel_options_);
  impl_->nsolid = ga::NSolidService::NewStub(impl_->channel);
  impl_->metrics = otlp_metrics::MetricsService::NewStub(impl_->channel);
  impl_->logs = otlp_logs::LogsService::NewStub(impl_->channel);
  impl_->traces = otlp_trace::TraceService::NewStub(impl_->channel);
  impl_->profiles = otlp_profiles::ProfilesService::NewStub(impl_->channel);
  cur_endpoint_ = endpoint.target + (endpoint.tls ? "/tls" : "/plain") + endpoint.saas;
  return true;
}

void Agent::Loop() {
  std::string error;
  if (!Connect(&error)) Warn("%s", error.c_str());
  cur_interval_ = config().interval;
  if (SampleProcess(host_, &prev_sample_)) have_prev_ = true;
  OpenCommandStream();
  ScheduleMetrics();
  ScheduleGilWatch();
  ScheduleLoopWatch();
  UpdateContinuous();

  const uint64_t stop_grace_ns = 2000000000ull;
  uint64_t stop_started = 0;
  for (;;) {
    // AsyncNext's deadline is how the timers fire; posted tasks wake it early.
    uint64_t wait_ms = 1000;
    if (!timers_.empty()) {
      uint64_t now = MonotonicNs();
      uint64_t next = std::min_element(timers_.begin(), timers_.end(),
                                       [](const Timer& a, const Timer& b) {
                                         return a.at_ns < b.at_ns;
                                       })->at_ns;
      wait_ms = next > now ? std::min<uint64_t>((next - now) / 1000000 + 1, 1000) : 0;
    }
    if (stopping_) wait_ms = std::min<uint64_t>(wait_ms, 50);
    void* tag = nullptr;
    bool ok = false;
    auto st = impl_->cq.AsyncNext(&tag, &ok, After(wait_ms));
    if (st == grpc::CompletionQueue::SHUTDOWN) break;
    if (st == grpc::CompletionQueue::GOT_EVENT) static_cast<Op*>(tag)->Done(ok);
    if (!stopping_) RunDueTimers();
    if (stopping_ && !cq_shut_) {
      if (stop_started == 0) stop_started = MonotonicNs();
      bool idle;
      {
        std::lock_guard<std::mutex> lock(post_mu_);
        idle = stream_ == nullptr && calls_.empty() && !wake_pending_;
      }
      if (idle || MonotonicNs() - stop_started > stop_grace_ns) {
        cq_shut_ = true;
        impl_->wake.Cancel();
        impl_->cq.Shutdown();
      }
    }
  }
  connected_ = false;
}

void Agent::OpenCommandStream() {
  reconnect_timer_ = 0;
  if (stopping_ || impl_->nsolid == nullptr) return;
  stream_ = new CommandStream(this);
  sessions_++;
  stream_->Start();
  SendCrashRecords();
}

void Agent::OnStreamStarted() {
  connected_ = true;
  auth_failures_ = 0;
  Debug("command stream established");
}

// What crashed processes left in the spool, each as its own agent's exit
// event: tried with every new Command stream until the Console takes them
// all. A record is claimed by renaming it first, so two agents starting
// together don't both send it; one the Console doesn't take goes back.
void Agent::SendCrashRecords() {
  if (crash_dir_.empty() || crash_records_sent_ || crash_records_sending_ > 0 || stopping_ ||
      impl_->nsolid == nullptr)
    return;
  crash_records_sent_ = true;
  for (const std::string& name : LeftoverCrashRecords(crash_dir_, id_)) {
    std::string path = crash_dir_ + "/" + name;
    std::string claimed = path + ".sending-" + std::to_string(runtime_.pid);
    if (rename(path.c_str(), claimed.c_str()) != 0) continue;
    std::ifstream f(claimed);
    std::stringstream text;
    text << f.rdbuf();
    CrashRecord r;
    if (!ParseCrashRecord(text.str(), &r)) {
      Debug("dropping an unreadable crash record: %s", name.c_str());
      remove(claimed.c_str());
      continue;
    }
    ga::ExitEvent ev;
    Common(ev.mutable_common(), "", "exit");
    ev.mutable_common()->mutable_recorded()->set_seconds(r.time_ms / 1000);
    ev.mutable_common()->mutable_recorded()->set_nanoseconds((r.time_ms % 1000) * 1000000);
    ev.mutable_body()->set_code(r.signal);
    ev.mutable_body()->set_signal(r.signal_name);
    ev.mutable_body()->mutable_error()->set_message(r.message);
    ev.mutable_body()->mutable_error()->set_stack(r.stack);
    auto* call = new UnaryCall<ga::EventResponse>(this, &r.agent_id);
    // Sent as the stream starts: it waits for the channel to be up.
    call->ctx.set_wait_for_ready(true);
    crash_records_sending_++;
    call->done = [this, claimed, path](const grpc::Status& s) {
      crash_records_sending_--;
      if (s.ok()) {
        remove(claimed.c_str());
      } else {
        rename(claimed.c_str(), path.c_str());
        crash_records_sent_ = false;  // again with the next stream
      }
    };
    Debug("sending the crash record of agent %s (pid %u)", r.agent_id.c_str(), r.pid);
    Track(call);
    call->rpc = impl_->nsolid->PrepareAsyncExportExit(&call->ctx, ev, &impl_->cq);
    call->rpc->StartCall();
    call->rpc->Finish(&call->resp, &call->status, call);
  }
}

void Agent::OnStreamDone(int code, const std::string& message) {
  uint64_t established = stream_ != nullptr ? stream_->established_ns() : 0;
  delete stream_;
  stream_ = nullptr;
  connected_ = false;
  if (stopping_) return;
  // A stream that lived a while starts the backoff over.
  if (established != 0 && MonotonicNs() - established >= kRetryMaxMs * 1000000ull) {
    retry_interval_ms_ = kRetryInitialMs;
    auth_failures_ = 0;
  }
  if (code == static_cast<int>(grpc::StatusCode::UNAUTHENTICATED) &&
      ++auth_failures_ >= kMaxAuthFailures) {
    Warn("%s Unable to authenticate, please verify your token and network connection!",
         id_.c_str());
    return;
  }
  std::uniform_int_distribution<uint64_t> jitter(0, retry_interval_ms_ / 2);
  std::random_device rd;
  uint64_t delay = retry_interval_ms_ - jitter(rd);
  retry_interval_ms_ = std::min(retry_interval_ms_ * 2, kRetryMaxMs);
  Debug("command stream closed (%d %s); retrying in %" PRIu64 " ms", code, message.c_str(),
        delay);
  reconnect_timer_ = AddTimer(delay, [this] { OpenCommandStream(); });
}

void Agent::OnConfigChanged() {
  if (stopping_) return;
  Config cfg = config();
  Endpoint endpoint;
  std::string error;
  if (ResolveEndpoint(cfg, &endpoint, &error)) {
    std::string key = endpoint.target + (endpoint.tls ? "/tls" : "/plain") + endpoint.saas;
    if (key != cur_endpoint_) {
      Debug("endpoint changed; reconnecting");
      if (stream_ != nullptr) stream_->Cancel();
      Connect(&error);
      retry_interval_ms_ = kRetryInitialMs;
      if (stream_ == nullptr && reconnect_timer_ == 0) OpenCommandStream();
    }
  }
  if (cfg.interval != cur_interval_) {
    cur_interval_ = cfg.interval;
    CancelTimer(metrics_timer_);
    ScheduleMetrics();
  }
  UpdateContinuous();
}

// A tick is a quarter of the threshold, between 5 and 100 ms: a hold is
// reported within the threshold and one tick of the first waiter's request.
void Agent::ScheduleGilWatch() {
  if (gil_unwatched_) return;
  uint64_t tick = std::clamp<uint64_t>(config().gil_hold_threshold / 4, 5, 100);
  gil_timer_ = AddTimer(tick, [this] {
    WatchGil();
    ScheduleGilWatch();
  });
}

// One thread holding the GIL while another waits for it is a hold: the same
// holder and switch count, with a drop request pending, tick after tick.
// Past gilHoldThreshold it is reported once, with the holder's stack, and
// again when it ends.
void Agent::WatchGil() {
  if (gil_sampler_ == nullptr) {
    std::string error;
    gil_sampler_ = bridge_->NewSampler(&error);
    if (gil_sampler_ == nullptr) {
      Debug("GIL holds aren't watched: %s", error.c_str());
      gil_unwatched_ = true;
      return;
    }
  }
  StackSampler::Gil gil;
  if (!gil_sampler_->ReadGil(&gil)) return;
  uint64_t now = MonotonicNs();
  bool waited = gil.locked && gil.requested && gil.holder != 0;
  if (waited && gil_hold_.since_ns != 0 && gil.switches == gil_hold_.switches &&
      gil.holder == gil_hold_.holder) {
    uint64_t held_ms = (now - gil_hold_.since_ns) / 1000000;
    if (!gil_hold_.reported && held_ms >= config().gil_hold_threshold) {
      gil_hold_.reported = true;
      Blocked b;
      b.reason = ga::BLOCKED_REASON_GIL_HOLD;
      b.blocked_ms = held_ms;
      b.gil_holder = gil_hold_.native_id;
      // A stack that changed under the walk is left out; the event still goes.
      std::vector<StackFrame> frames;
      if (!gil_sampler_->Stack(gil_hold_.holder, &frames)) frames.clear();
      SendBlocked(b, gil_sampler_.get(), frames);
    }
    return;
  }
  if (gil_hold_.reported) {
    Blocked b;
    b.reason = ga::BLOCKED_REASON_GIL_HOLD;
    b.blocked_ms = (now - gil_hold_.since_ns) / 1000000;
    SendUnblocked(b);
  }
  gil_hold_ = GilHold{};
  if (waited) {
    gil_hold_.since_ns = now;
    gil_hold_.switches = gil.switches;
    gil_hold_.holder = gil.holder;
    gil_hold_.native_id = gil.holder_native_id;
  }
}

// The same ticks for asyncio's callbacks, against blockedLoopThreshold.
void Agent::ScheduleLoopWatch() {
  uint64_t tick = std::clamp<uint64_t>(config().blocked_loop_threshold / 4, 5, 100);
  loop_timer_ = AddTimer(tick, [this] {
    WatchLoops();
    ScheduleLoopWatch();
  });
}

// A callback that runs past blockedLoopThreshold is reported once, with its
// thread's stack, and again when it ends. One report per loop at a time.
void Agent::WatchLoops() {
  Config cfg = config();
  if (cfg.asyncio_tracking != loops_tracked_) {
    loops_tracked_ = cfg.asyncio_tracking;
    bridge_->TrackLoops(loops_tracked_);
  }
  for (auto it = loop_reports_.begin(); it != loop_reports_.end();) {
    uint64_t ns = bridge_->TakeLoopUnblocked(it->first, it->second.serial);
    if (ns == 0) {
      ++it;
      continue;
    }
    Blocked b = it->second.event;
    b.blocked_ms = ns / 1000000;
    SendUnblocked(b);
    it = loop_reports_.erase(it);
  }
  loop_threads_.clear();
  bridge_->ReadLoops(&loop_threads_);
  uint64_t now = MonotonicNs();
  for (const LoopThread& t : loop_threads_) {
    if (t.started_ns == 0 || loop_reports_.count(t.slot) != 0) continue;
    uint64_t& seen = loop_seen_[t.slot];
    if (seen == t.serial) continue;
    uint64_t ms = now > t.started_ns ? (now - t.started_ns) / 1000000 : 0;
    if (ms < cfg.blocked_loop_threshold) continue;
    seen = t.serial;
    if (loop_sampler_ == nullptr) {
      std::string error;
      loop_sampler_ = bridge_->NewSampler(&error);
      if (loop_sampler_ == nullptr) Debug("blocked callbacks come without stacks: %s", error.c_str());
    }
    // Marked first, so its end can't go unseen; it ended already if not.
    if (!bridge_->MarkLoopReported(t.slot, t.serial)) continue;
    std::vector<StackFrame> frames;
    if (loop_sampler_ != nullptr && !loop_sampler_->Stack(t.handle, &frames)) frames.clear();
    // The stack is the callback's only if it still ran after the walk.
    std::vector<LoopThread> after;
    bridge_->ReadLoops(&after);
    bool same = false;
    for (const LoopThread& a : after)
      same = same || (a.slot == t.slot && a.serial == t.serial && a.started_ns == t.started_ns);
    if (!same) continue;
    Blocked b;
    b.reason = ga::BLOCKED_REASON_EVENT_LOOP;
    // The main thread's loop is thread 0, as N|Solid's main thread is;
    // another thread's goes by its native id.
    b.thread_id = t.main ? 0 : static_cast<int32_t>(t.native_id);
    b.blocked_ms = ms;
    b.loop_id = t.slot;
    b.callbacks = static_cast<int32_t>(std::min<uint64_t>(t.serial, INT32_MAX));
    SendBlocked(b, loop_sampler_.get(), frames);
    loop_reports_[t.slot] = LoopReport{t.serial, b};
  }
}

void Agent::SendBlocked(const Blocked& b, StackSampler* sampler,
                        const std::vector<StackFrame>& frames) {
  if (impl_->nsolid == nullptr || exited_) return;
  ga::BlockedLoopEvent ev;
  Common(ev.mutable_common(), "", "loop_blocked");
  ga::BlockedLoopBody* body = ev.mutable_body();
  body->set_thread_id(b.thread_id);
  body->set_blocked_for(static_cast<int32_t>(std::min<uint64_t>(b.blocked_ms, INT32_MAX)));
  body->set_loop_id(b.loop_id);
  body->set_callback_cntr(b.callbacks);
  body->set_reason(static_cast<ga::BlockedReason>(b.reason));
  if (b.gil_holder != 0) body->set_gil_holder_thread_id(static_cast<int64_t>(b.gil_holder));
  for (const StackFrame& f : frames) {
    const ProfileFunction& fn = sampler->Function(f.function);
    ga::Stack* st = body->add_stack();
    st->set_script_name(fn.file);
    st->set_function_name(fn.name);
    st->set_line_number(f.line);
  }
  auto* call = new UnaryCall<ga::EventResponse>(this);
  Track(call);
  call->rpc = impl_->nsolid->PrepareAsyncExportBlockedLoop(&call->ctx, ev, &impl_->cq);
  call->rpc->StartCall();
  call->rpc->Finish(&call->resp, &call->status, call);
}

void Agent::SendUnblocked(const Blocked& b) {
  if (impl_->nsolid == nullptr || exited_) return;
  ga::UnblockedLoopEvent ev;
  Common(ev.mutable_common(), "", "loop_unblocked");
  ga::UnblockedLoopBody* body = ev.mutable_body();
  body->set_thread_id(b.thread_id);
  body->set_blocked_for(static_cast<int32_t>(std::min<uint64_t>(b.blocked_ms, INT32_MAX)));
  body->set_loop_id(b.loop_id);
  body->set_callback_cntr(b.callbacks);
  body->set_reason(static_cast<ga::BlockedReason>(b.reason));
  auto* call = new UnaryCall<ga::EventResponse>(this);
  Track(call);
  call->rpc = impl_->nsolid->PrepareAsyncExportUnblockedLoop(&call->ctx, ev, &impl_->cq);
  call->rpc->StartCall();
  call->rpc->Finish(&call->resp, &call->status, call);
}

void Agent::ScheduleMetrics() {
  metrics_timer_ = AddTimer(cur_interval_, [this] {
    CollectMetrics();
    if (!config().pause_metrics) SendMetrics();
    ScheduleMetrics();
  });
}

ResourceInfo Agent::Resource() const {
  Config cfg = config();
  ResourceInfo res;
  res.app = cfg.app;
  res.app_version = cfg.app_version;
  res.agent_id = id_;
  res.hostname = cfg.hostname.empty() ? host_.hostname : cfg.hostname;
  res.runtime_name = runtime_.name;
  res.runtime_version = runtime_.version;
  res.runtime_description = runtime_.description;
  res.agent_version = NSOLID_AGENT_VERSION;
  res.pid = runtime_.pid;
  return res;
}

void Agent::CollectMetrics() {
  ResourceInfo res = Resource();
  ProcessSample now;
  SampleProcess(host_, &now);
  GcSample gc;
  bridge_->ReadGc(&gc);
  GilSample gil;
  bridge_->ReadGil(&gil);
  // The loop's idle share over the interval since the last sample.
  LoopSample loop;
  bridge_->ReadLoopTotals(&loop);
  uint64_t loop_ns = MonotonicNs();
  if (loop.present && prev_loop_.present && loop_ns > prev_loop_ns_ &&
      loop.idle_ns >= prev_loop_.idle_ns) {
    loop.idle_share = std::clamp(static_cast<double>(loop.idle_ns - prev_loop_.idle_ns) /
                                     static_cast<double>(loop_ns - prev_loop_ns_),
                                 0.0, 1.0);
  }
  prev_loop_ = loop;
  prev_loop_ns_ = loop_ns;
  MetricsInput in;
  in.resource = &res;
  in.host = &host_;
  in.now = &now;
  in.prev = have_prev_ ? &prev_sample_ : nullptr;
  in.start_unix_ns = start_unix_ns_;
  in.gc = &gc;
  in.gil = &gil;
  in.loop = &loop;
  in.scope_version = NSOLID_AGENT_VERSION;
  impl_->last_metrics.Clear();
  BuildMetrics(in, &impl_->last_metrics);
  impl_->have_metrics = true;
  prev_sample_ = now;
  have_prev_ = true;
}

void Agent::AddLog(const std::string& scope, LogRecord&& record) {
  bool schedule = false, now = false;
  {
    std::lock_guard<std::mutex> lock(impl_->telemetry_mu);
    size_t waiting = impl_->logs_waiting.size() + impl_->spans_waiting.size();
    if (waiting >= kTelemetryCap) {
      logs_dropped_++;
      return;
    }
    impl_->logs_waiting.push_back({scope, std::move(record)});
    schedule = !impl_->flush_scheduled;
    now = waiting + 1 >= kTelemetryBatch && !impl_->flush_now;
    impl_->flush_scheduled = true;
    impl_->flush_now = impl_->flush_now || now;
  }
  if (schedule || now) ScheduleTelemetry(now);
}

void Agent::AddSpan(const std::string& scope, const std::string& scope_version, Span&& span) {
  bool schedule = false, now = false;
  {
    std::lock_guard<std::mutex> lock(impl_->telemetry_mu);
    size_t waiting = impl_->logs_waiting.size() + impl_->spans_waiting.size();
    if (waiting >= kTelemetryCap) {
      spans_dropped_++;
      return;
    }
    impl_->spans_waiting.push_back({scope, scope_version, std::move(span)});
    schedule = !impl_->flush_scheduled;
    now = waiting + 1 >= kTelemetryBatch && !impl_->flush_now;
    impl_->flush_scheduled = true;
    impl_->flush_now = impl_->flush_now || now;
  }
  if (schedule || now) ScheduleTelemetry(now);
}

void Agent::ScheduleTelemetry(bool now) {
  // From any thread: the timer belongs to T1.
  Post([this, now] {
    if (now) {
      FlushTelemetry();
    } else {
      AddTimer(kTelemetryDelayMs, [this] { FlushTelemetry(); });
    }
  });
}

// On T1: everything waiting, in requests of at most kTelemetryBatch records,
// grouped by instrumentation scope.
void Agent::FlushTelemetry() {
  std::vector<Impl::PendingLog> logs;
  std::vector<Impl::PendingSpan> spans;
  {
    std::lock_guard<std::mutex> lock(impl_->telemetry_mu);
    logs.swap(impl_->logs_waiting);
    spans.swap(impl_->spans_waiting);
    impl_->flush_scheduled = false;
    impl_->flush_now = false;
  }
  if (logs.empty() && spans.empty()) return;
  if (stopping_ || impl_->logs == nullptr) return;
  ResourceInfo res = Resource();

  for (size_t first = 0; first < logs.size(); first += kTelemetryBatch) {
    size_t last = std::min(logs.size(), first + kTelemetryBatch);
    otlp_logs::ExportLogsServiceRequest req;
    auto* rl = req.add_resource_logs();
    FillResource(res, rl->mutable_resource());
    std::map<std::string, opentelemetry::proto::logs::v1::ScopeLogs*> scopes;
    for (size_t i = first; i < last; i++) {
      auto& sl = scopes[logs[i].scope];
      if (sl == nullptr) {
        sl = rl->add_scope_logs();
        sl->mutable_scope()->set_name(logs[i].scope);
      }
      *sl->add_log_records() = std::move(logs[i].record);
    }
    const uint64_t count = last - first;
    auto* call = new UnaryCall<otlp_logs::ExportLogsServiceResponse>(this);
    call->ctx.set_compression_algorithm(GRPC_COMPRESS_GZIP);
    call->done = [this, count](const grpc::Status& s) {
      if (s.ok()) logs_sent_ += count;
    };
    Track(call);
    call->rpc = impl_->logs->PrepareAsyncExport(&call->ctx, req, &impl_->cq);
    call->rpc->StartCall();
    call->rpc->Finish(&call->resp, &call->status, call);
  }

  for (size_t first = 0; first < spans.size(); first += kTelemetryBatch) {
    size_t last = std::min(spans.size(), first + kTelemetryBatch);
    otlp_trace::ExportTraceServiceRequest req;
    auto* rs = req.add_resource_spans();
    FillResource(res, rs->mutable_resource());
    std::map<std::pair<std::string, std::string>, opentelemetry::proto::trace::v1::ScopeSpans*>
        scopes;
    for (size_t i = first; i < last; i++) {
      auto& ss = scopes[{spans[i].scope, spans[i].scope_version}];
      if (ss == nullptr) {
        ss = rs->add_scope_spans();
        ss->mutable_scope()->set_name(spans[i].scope);
        ss->mutable_scope()->set_version(spans[i].scope_version);
      }
      *ss->add_spans() = std::move(spans[i].span);
    }
    const uint64_t count = last - first;
    auto* call = new UnaryCall<otlp_trace::ExportTraceServiceResponse>(this);
    call->ctx.set_compression_algorithm(GRPC_COMPRESS_GZIP);
    call->done = [this, count](const grpc::Status& s) {
      if (s.ok()) spans_sent_ += count;
    };
    Track(call);
    call->rpc = impl_->traces->PrepareAsyncExport(&call->ctx, req, &impl_->cq);
    call->rpc->StartCall();
    call->rpc->Finish(&call->resp, &call->status, call);
  }
}

void Agent::SendMetrics() {
  if (stopping_ || impl_->metrics == nullptr || !impl_->have_metrics) return;
  otlp_metrics::ExportMetricsServiceRequest req;
  *req.add_resource_metrics() = impl_->last_metrics;
  auto* call = new UnaryCall<otlp_metrics::ExportMetricsServiceResponse>(this);
  call->ctx.set_compression_algorithm(GRPC_COMPRESS_GZIP);
  call->done = [this](const grpc::Status& s) {
    if (s.ok()) metrics_exports_++;
  };
  Track(call);
  call->rpc = impl_->metrics->PrepareAsyncExport(&call->ctx, req, &impl_->cq);
  call->rpc->StartCall();
  call->rpc->Finish(&call->resp, &call->status, call);
}

void Agent::OnCommand(const void* raw) {
  const auto& req = *static_cast<const ga::CommandRequest*>(raw);
  commands_++;
  const std::string& cmd = req.command();
  const std::string& rid = req.requestid();
  Debug("command %s (%s)", cmd.c_str(), rid.c_str());

  auto unary = [this](auto prepare, const auto& message) {
    auto* call = new UnaryCall<ga::EventResponse>(this);
    Track(call);
    call->rpc = prepare(&call->ctx, message);
    call->rpc->StartCall();
    call->rpc->Finish(&call->resp, &call->status, call);
  };
  ga::NSolidService::Stub* stub = impl_->nsolid.get();
  grpc::CompletionQueue* cq = &impl_->cq;

  if (cmd == "info") {
    Config cfg = config();
    ga::InfoEvent ev;
    Common(ev.mutable_common(), rid, cmd);
    auto* b = ev.mutable_body();
    b->set_app(cfg.app);
    if (!cfg.app_version.empty()) b->set_appversion(cfg.app_version);
    b->set_arch(host_.arch);
    b->set_cpucores(host_.cpu_cores);
    b->set_cpumodel(host_.cpu_model);
    b->set_execpath(runtime_.exec_path);
    b->set_hostname(cfg.hostname.empty() ? host_.hostname : cfg.hostname);
    b->set_id(id_);
    b->set_main(runtime_.main);
    b->set_nodeenv(cfg.env);
    b->set_pid(runtime_.pid);
    b->set_platform(host_.platform);
    b->set_processstart(host_.process_start_ms);
    for (const auto& t : cfg.tags) b->add_tags(t);
    b->set_totalmem(host_.total_mem);
    for (const auto& [k, v] : runtime_.versions) (*b->mutable_versions())[k] = v;
    (*b->mutable_versions())["nsolid"] = NSOLID_AGENT_VERSION;
    b->set_runtimename(runtime_.name);
    b->set_runtimeversion(runtime_.version);
    for (const auto& f : runtime_.flags) b->add_runtimeflags(f);
    unary([&](grpc::ClientContext* ctx, const ga::InfoEvent& m) {
      return stub->PrepareAsyncExportInfo(ctx, m, cq);
    }, ev);
  } else if (cmd == "packages") {
    bool posted = bridge_->Post([this, rid, cmd] {
      auto ev = std::make_shared<ga::PackagesEvent>();
      std::string error;
      if (!bridge_->Packages(ev->mutable_body(), &error)) {
        ev->mutable_body()->Clear();
        auto* e = ev->mutable_common()->mutable_error();
        e->set_code(500);
        e->set_message(error);
      }
      Post([this, ev, rid, cmd] {
        if (stopping_) return;
        Common(ev->mutable_common(), rid, cmd);  // keeps the error, if any
        auto* call = new UnaryCall<ga::EventResponse>(this);
        Track(call);
        call->rpc = impl_->nsolid->PrepareAsyncExportPackages(&call->ctx, *ev, &impl_->cq);
        call->rpc->StartCall();
        call->rpc->Finish(&call->resp, &call->status, call);
      });
    });
    if (!posted) Debug("packages: Python takes no more work");
  } else if (cmd == "startup_times") {
    ga::StartupTimesEvent ev;
    Common(ev.mutable_common(), rid, cmd);
    for (const auto& [name, mono] : bridge_->StartupMarks()) {
      if (mono >= host_.process_start_mono_ns)
        (*ev.mutable_body())[name] = mono - host_.process_start_mono_ns;
    }
    unary([&](grpc::ClientContext* ctx, const ga::StartupTimesEvent& m) {
      return stub->PrepareAsyncExportStartupTimes(ctx, m, cq);
    }, ev);
  } else if (cmd == "reconfigure") {
    if (req.args().has_reconfigure()) {
      std::lock_guard<std::mutex> lock(config_mu_);
      ApplyReconfigure(&config_, req.args().reconfigure());
    }
    OnConfigChanged();
    ga::ReconfigureEvent ev;
    Common(ev.mutable_common(), rid, cmd);
    ToReconfigure(config(), ev.mutable_body());
    // What runs: on where it can't (no sampler here), it reads as off.
    ev.mutable_body()->set_contcpuprofile(continuous_ != nullptr);
    unary([&](grpc::ClientContext* ctx, const ga::ReconfigureEvent& m) {
      return stub->PrepareAsyncExportReconfigure(ctx, m, cq);
    }, ev);
  } else if (cmd == "metrics") {
    if (!impl_->have_metrics) CollectMetrics();
    ga::MetricsEvent ev;
    Common(ev.mutable_common(), rid, cmd);
    *ev.mutable_body()->add_resource_metrics() = impl_->last_metrics;
    unary([&](grpc::ClientContext* ctx, const ga::MetricsEvent& m) {
      return stub->PrepareAsyncExportMetrics(ctx, m, cq);
    }, ev);
  } else if (cmd == "source_code") {
    const auto& args = req.args().source_code();
    if (!config().source_code_enabled) {
      ga::SourceCodeEvent ev;
      Common(ev.mutable_common(), rid, cmd);
      ev.mutable_common()->mutable_error()->set_code(404);
      ev.mutable_common()->mutable_error()->set_message("source code is disabled");
      ev.set_thread_id(args.thread_id());
      ev.set_path(args.path());
      unary([&](grpc::ClientContext* ctx, const ga::SourceCodeEvent& m) {
        return stub->PrepareAsyncExportSourceCode(ctx, m, cq);
      }, ev);
      return;
    }
    std::string path = args.path();
    int64_t thread_id = args.thread_id();
    bridge_->Post([this, rid, cmd, path, thread_id] {
      auto ev = std::make_shared<ga::SourceCodeEvent>();
      ev->set_thread_id(thread_id);
      ev->set_path(path);
      std::string code, error;
      bool ok = bridge_->SourceCode(path, &code, &error);
      if (ok) ev->set_code(std::move(code));
      Post([this, ev, rid, cmd, ok, error] {
        if (stopping_) return;
        Common(ev->mutable_common(), rid, cmd);
        if (!ok) {
          ev->mutable_common()->mutable_error()->set_code(404);
          ev->mutable_common()->mutable_error()->set_message(error);
        }
        auto* call = new UnaryCall<ga::EventResponse>(this);
        Track(call);
        call->rpc = impl_->nsolid->PrepareAsyncExportSourceCode(&call->ctx, *ev, &impl_->cq);
        call->rpc->StartCall();
        call->rpc->Finish(&call->resp, &call->status, call);
      });
    });
  } else if (cmd == "profile") {
    StartProfile(rid, &req.args().profile());
  } else if (cmd == "heap_census") {
    StartHeapCensus(rid, &req.args().profile());
  } else if (cmd == "heap_profile" || cmd == "heap_sampling") {
    StartHeapWindow(rid, &req.args().profile(), cmd);
  } else if (cmd == "snapshot") {
    StartHeapSnapshot(rid, &req.args().profile());
  }
  // Other commands are ignored, as N|Solid's agent ignores what it doesn't know.
}

// A request's metadata, serialized for the Asset that answers it.
static std::string Metadata(const ga::ProfileArgs& args) {
  std::string metadata;
  if (!args.metadata().SerializeToString(&metadata)) metadata.clear();
  return metadata;
}

// As N|Solid: with assetsEnabled off, the agent takes no profile, heap
// profile, heap sampling, heap census or snapshot.
// Its message, with N|Solid's own code for the error, and the request's
// metadata, are N|Solid's.
bool Agent::RefuseAssets(const std::string& rid, const std::string& cmd, uint64_t thread_id,
                         const std::string& metadata) {
  if (config().assets_enabled) return false;
  SendAssetError(rid, cmd, thread_id, 500, "Assets collection disabled(1008)", metadata);
  return true;
}

// One Asset carrying the error, as N|Solid replies.
void Agent::SendAssetError(const std::string& rid, const std::string& cmd, uint64_t thread_id,
                           int code, const std::string& message, const std::string& metadata) {
  ga::Asset asset;
  Common(asset.mutable_common(), rid, cmd);
  asset.mutable_common()->mutable_error()->set_code(code);
  asset.mutable_common()->mutable_error()->set_message(message);
  asset.set_thread_id(thread_id);
  if (!metadata.empty() && !asset.mutable_metadata()->ParseFromString(metadata)) {
    asset.clear_metadata();
  }
  asset.set_complete(true);
  auto* call = new StreamCall<ga::Asset>(this);
  Track(call);
  call->messages.push_back(std::move(asset));
  call->rpc = impl_->nsolid->PrepareAsyncExportAsset(&call->ctx, &call->resp, &impl_->cq);
  call->rpc->StartCall(call);
}

void Agent::StartProfile(const std::string& rid, const void* args_ptr) {
  const auto& args = *static_cast<const ga::ProfileArgs*>(args_ptr);
  const uint64_t thread_id = args.thread_id();
  if (RefuseAssets(rid, "profile", thread_id, Metadata(args))) return;
  if (profiler_) return SendAssetError(rid, "profile", thread_id, 409, "a CPU profile is running");
  // As N|Solid refuses one while its continuous profiler runs.
  if (continuous_) {
    return SendAssetError(rid, "profile", thread_id, 409,
                          "continuous CPU profiling is on (contCpuProfile)");
  }
  std::string error;
  auto sampler = bridge_->NewSampler(&error);
  if (!sampler) {
    return SendAssetError(rid, "profile", thread_id, 404,
                          "CPU profiles aren't available: " + error);
  }
  ProfileOptions options;
  options.thread_id = thread_id;
  options.duration_ms = std::min(args.duration() != 0 ? args.duration() : kProfileDefaultMs,
                                 kProfileMaxMs);
  auto profiler = std::make_unique<CpuProfiler>(std::move(sampler), options);
  const uint64_t token = ++profile_token_;
  bool started = profiler->Start([this, token] {
    // On the profiler's thread. Once the agent stops, nobody takes it.
    Post([this, token] {
      if (!stopping_ && profiler_ && token == profile_token_) OnProfileDone();
    });
  });
  if (!started) {
    return SendAssetError(rid, "profile", thread_id, 410,
                          "thread " + std::to_string(thread_id) + " is not a Python thread here");
  }
  profiler_ = std::move(profiler);
  profile_request_id_ = rid;
  profile_thread_ = thread_id;
  profile_names_.clear();
  // The threads' names now, for threads that end before the profile does,
  // and in case Python is too busy to answer when it ends.
  bridge_->Post([this, token] {
    auto names = std::make_shared<std::map<uint64_t, std::string>>(bridge_->ThreadNames());
    Post([this, token, names] {
      if (profiler_ && token == profile_token_) profile_names_ = std::move(*names);
    });
  });
  // The request's metadata goes back with the profile; none if it won't serialize.
  if (!args.metadata().SerializeToString(&profile_metadata_)) profile_metadata_.clear();
  Debug("profile %s: %" PRIu64 " ms, thread %" PRIu64, rid.c_str(), options.duration_ms, thread_id);
}

// Threads other than the main one are named in the profile: Python knows
// their names, so T2 asks it again, for a second at most. Names it gave when
// the profile started fill in for threads gone since, or for all of them if
// it doesn't answer in time.
void Agent::OnProfileDone() {
  if (profiler_->SplitThreads().empty()) return SendProfile({});
  const uint64_t token = profile_token_;
  auto timer = std::make_shared<uint64_t>(0);
  *timer = AddTimer(kThreadNamesWaitMs, [this, token] {
    if (profiler_ && token == profile_token_) SendProfile(profile_names_);
  });
  bool posted = bridge_->Post([this, token, timer] {
    auto names = std::make_shared<std::map<uint64_t, std::string>>(bridge_->ThreadNames());
    Post([this, token, timer, names] {
      if (stopping_ || !profiler_ || token != profile_token_) return;
      CancelTimer(*timer);
      names->insert(profile_names_.begin(), profile_names_.end());  // keeps the newer names
      SendProfile(*names);
    });
  });
  if (!posted) {
    CancelTimer(*timer);
    SendProfile(profile_names_);
  }
}

void Agent::SendProfile(const std::map<uint64_t, std::string>& thread_names) {
  std::unique_ptr<CpuProfiler> profiler = std::move(profiler_);
  profile_token_++;
  profiler->Stop();  // its thread has ended or is ending
  const std::string json = profiler->Json(thread_names);
  SendAsset(profile_request_id_, "profile", profile_thread_, json, "v8.cpuprofile",
            profile_metadata_, profiler->start_unix_ms(), profiler->end_unix_ms());
  Debug("profile %s: %zu samples, %zu bytes", profile_request_id_.c_str(), profiler->samples(),
        json.size());
}

void Agent::SendAsset(const std::string& rid, const std::string& cmd, uint64_t thread_id,
                      const std::string& data, const std::string& format,
                      const std::string& metadata, uint64_t start_unix_ms,
                      uint64_t end_unix_ms) {
  auto* call = new StreamCall<ga::Asset>(this);
  for (size_t at = 0; at < data.size() || at == 0; at += kAssetChunk) {
    ga::Asset asset;
    Common(asset.mutable_common(), rid, cmd);
    asset.set_thread_id(thread_id);
    if (at == 0) {
      if (!asset.mutable_metadata()->ParseFromString(metadata)) asset.clear_metadata();
      if (!format.empty()) asset.set_format(format);
    }
    asset.set_data(data.substr(at, kAssetChunk));
    if (at + kAssetChunk >= data.size()) {
      asset.set_complete(true);
      asset.set_duration(end_unix_ms - start_unix_ms);
      asset.set_start_ts(static_cast<double>(start_unix_ms));
      asset.set_end_ts(static_cast<double>(end_unix_ms));
    }
    call->messages.push_back(std::move(asset));
  }
  Track(call);
  call->rpc = impl_->nsolid->PrepareAsyncExportAsset(&call->ctx, &call->resp, &impl_->cq);
  call->rpc->StartCall(call);
}

// The census walks the heap holding the GIL, on T2; T1 sends it. One at a
// time: a second would only wait behind the first for the same answer.
void Agent::StartHeapCensus(const std::string& rid, const void* args_ptr) {
  const auto& args = *static_cast<const ga::ProfileArgs*>(args_ptr);
  const std::string cmd = "heap_census";
  const uint64_t thread_id = args.thread_id();
  if (RefuseAssets(rid, cmd, thread_id, Metadata(args))) return;
  // Python's threads share one heap: thread 0 stands for it.
  if (thread_id != 0) {
    return SendAssetError(rid, cmd, thread_id, 400,
                          "a heap census covers the whole process: ask for thread 0");
  }
  if (census_running_) return SendAssetError(rid, cmd, thread_id, 409, "a heap census is running");
  std::string metadata;
  if (!args.metadata().SerializeToString(&metadata)) metadata.clear();
  const uint32_t max_types = args.heap_census().max_types();
  census_running_ = true;
  bool posted = bridge_->Post([this, rid, cmd, thread_id, max_types, metadata] {
    auto json = std::make_shared<std::string>();
    std::string error;
    const uint64_t start_ms = UnixNs() / 1000000;
    const bool ok = bridge_->HeapCensus(max_types, json.get(), &error);
    const uint64_t end_ms = UnixNs() / 1000000;
    Post([this, rid, cmd, thread_id, metadata, json, ok, error, start_ms, end_ms] {
      census_running_ = false;
      if (stopping_) return;
      if (!ok) return SendAssetError(rid, cmd, thread_id, 500, "heap census failed: " + error);
      SendAsset(rid, cmd, thread_id, *json, "cpython.heapcensus", metadata, start_ms, end_ms);
      Debug("heap census %s: %zu bytes in %" PRIu64 " ms", rid.c_str(), json->size(),
            end_ms - start_ms);
    });
  });
  if (!posted) {
    census_running_ = false;
    SendAssetError(rid, cmd, thread_id, 503, "Python takes no more work");
  }
}

// A heap snapshot walks the heap holding the GIL, on T2, as a census does;
// T1 sends it. The request, or redactSnapshots, redacts it. As N|Solid's
// agent, disableSnapshots refuses it with N|Solid's code, and one runs at a
// time.
void Agent::StartHeapSnapshot(const std::string& rid, const void* args_ptr) {
  const auto& args = *static_cast<const ga::ProfileArgs*>(args_ptr);
  const std::string cmd = "snapshot";
  const uint64_t thread_id = args.thread_id();
  const std::string metadata = Metadata(args);
  if (RefuseAssets(rid, cmd, thread_id, metadata)) return;
  const Config cfg = config();
  if (cfg.disable_snapshots) {
    return SendAssetError(rid, cmd, thread_id, 500, "Heap Snapshots disabled(1004)", metadata);
  }
  // Python's threads share one heap: thread 0 stands for it.
  if (thread_id != 0) {
    return SendAssetError(rid, cmd, thread_id, 400,
                          "a heap snapshot covers the whole process: ask for thread 0", metadata);
  }
  if (snapshot_running_) {
    return SendAssetError(rid, cmd, thread_id, 409, "Operation already in progress(1001)",
                          metadata);
  }
  const bool redacted = args.heap_snapshot().redacted() || cfg.redact_snapshots;
  snapshot_running_ = true;
  bool posted = bridge_->Post([this, rid, cmd, thread_id, redacted, metadata] {
    auto json = std::make_shared<std::string>();
    std::string error;
    const uint64_t start_ms = UnixNs() / 1000000;
    const bool ok = bridge_->HeapSnapshot(redacted, json.get(), &error);
    const uint64_t end_ms = UnixNs() / 1000000;
    Post([this, rid, cmd, thread_id, metadata, json, ok, error, start_ms, end_ms] {
      snapshot_running_ = false;
      if (stopping_) return;
      if (!ok) {
        return SendAssetError(rid, cmd, thread_id, 500, "heap snapshot failed: " + error,
                              metadata);
      }
      SendAsset(rid, cmd, thread_id, *json, "v8.heapsnapshot", metadata, start_ms, end_ms);
      Debug("heap snapshot %s: %zu bytes in %" PRIu64 " ms", rid.c_str(), json->size(),
            end_ms - start_ms);
    });
  });
  if (!posted) {
    snapshot_running_ = false;
    SendAssetError(rid, cmd, thread_id, 503, "Python takes no more work", metadata);
  }
}

// A heap window: heap_profile (tracemalloc traces every allocation) or
// heap_sampling (the allocator hook samples them), started on T2. At its
// end T2 turns what is still live into a .heapprofile, and T1 sends it.
// Python's threads share one heap, so thread 0 stands for it. If the agent
// stops first, the module stops the tracing or sampling (module.cc).
void Agent::StartHeapWindow(const std::string& rid, const void* args_ptr,
                            const std::string& cmd) {
  const auto& args = *static_cast<const ga::ProfileArgs*>(args_ptr);
  const uint64_t thread_id = args.thread_id();
  const std::string what = cmd == "heap_profile" ? "a heap profile" : "heap sampling";
  if (RefuseAssets(rid, cmd, thread_id, Metadata(args))) return;
  if (thread_id != 0) {
    return SendAssetError(rid, cmd, thread_id, 400,
                          what + " covers the whole process: ask for thread 0");
  }
  bool& running = HeapWindowRunning(cmd);
  if (running) return SendAssetError(rid, cmd, thread_id, 409, what + " is running");
  const uint64_t duration =
      std::min(args.duration() != 0 ? args.duration() : kProfileDefaultMs, kProfileMaxMs);
  const uint64_t interval = cmd == "heap_sampling" ? args.heap_sampling().sample_interval() : 0;
  const uint32_t depth = cmd == "heap_sampling" ? args.heap_sampling().stack_depth() : 0;
  std::string metadata;
  if (!args.metadata().SerializeToString(&metadata)) metadata.clear();
  running = true;
  bool posted = bridge_->Post([this, rid, cmd, duration, interval, depth, metadata] {
    std::string error;
    const int code = bridge_->HeapWindowStart(cmd, interval, depth, &error);
    const uint64_t start_ms = UnixNs() / 1000000;
    Post([this, rid, cmd, duration, metadata, code, error, start_ms] {
      if (stopping_) return;
      if (code != 0) {
        HeapWindowRunning(cmd) = false;
        return SendAssetError(rid, cmd, 0, code,
                              code == 409 ? error : cmd + " failed: " + error);
      }
      Debug("%s %s: %" PRIu64 " ms", cmd.c_str(), rid.c_str(), duration);
      AddTimer(duration, [this, rid, cmd, metadata, start_ms] {
        StopHeapWindow(rid, cmd, metadata, start_ms);
      });
    });
  });
  if (!posted) {
    running = false;
    SendAssetError(rid, cmd, thread_id, 503, "Python takes no more work");
  }
}

void Agent::StopHeapWindow(const std::string& rid, const std::string& cmd,
                           const std::string& metadata, uint64_t start_ms) {
  bool posted = bridge_->Post([this, rid, cmd, metadata, start_ms] {
    auto json = std::make_shared<std::string>();
    std::string error;
    const uint64_t end_ms = UnixNs() / 1000000;
    const bool ok = bridge_->HeapWindowStop(cmd, json.get(), &error);
    const uint64_t took_ms = UnixNs() / 1000000 - end_ms;
    Post([this, rid, cmd, metadata, json, ok, error, start_ms, end_ms, took_ms] {
      HeapWindowRunning(cmd) = false;
      if (stopping_) return;
      if (!ok) return SendAssetError(rid, cmd, 0, 500, cmd + " failed: " + error);
      SendAsset(rid, cmd, 0, *json, "v8.heapprofile", metadata, start_ms, end_ms);
      Debug("%s %s: %zu bytes, %" PRIu64 " ms to write", cmd.c_str(), rid.c_str(), json->size(),
            took_ms);
    });
  });
  if (!posted) {
    HeapWindowRunning(cmd) = false;
    SendAssetError(rid, cmd, 0, 503, "Python takes no more work");
  }
}

void Agent::UpdateContinuous() {
  if (stopping_) return;
  Config cfg = config();
  const uint64_t interval = std::max<uint64_t>(cfg.cont_cpu_profile_interval, 1000);
  if (continuous_ && (!cfg.cont_cpu_profile || interval != continuous_interval_)) {
    // What it gathered since its last export still goes.
    std::unique_ptr<ContinuousProfiler> stopped = std::move(continuous_);
    auto rest = stopped->Stop();
    if (rest) SendContinuous(std::move(rest), 0);
    Debug("continuous CPU profiling stopped");
  }
  if (!cfg.cont_cpu_profile || continuous_) return;
  ContinuousOptions options;
  options.export_ms = interval;
  auto profiler = std::make_unique<ContinuousProfiler>(
      [this](std::string* error) { return bridge_->NewSampler(error); },
      [this] { return Resource(); }, options,
      [this](std::shared_ptr<ProfilesRequest> request, size_t samples) {
        // On the profiler's thread; T1 sends it.
        Post([this, request, samples]() mutable { SendContinuous(std::move(request), samples); });
      });
  std::string error;
  if (!profiler->Start(&error)) {
    if (!continuous_warned_) Warn("continuous CPU profiling isn't available: %s", error.c_str());
    continuous_warned_ = true;
    return;
  }
  continuous_ = std::move(profiler);
  continuous_interval_ = interval;
  Debug("continuous CPU profiling: an export every %" PRIu64 " ms", interval);
}

void Agent::SendContinuous(std::shared_ptr<ProfilesRequest> request, size_t samples) {
  if (stopping_ || impl_->profiles == nullptr || !request) return;
  auto* call = new UnaryCall<otlp_profiles::ExportProfilesServiceResponse>(this);
  call->ctx.set_compression_algorithm(GRPC_COMPRESS_GZIP);
  call->done = [this](const grpc::Status& s) {
    if (s.ok()) profiles_sent_++;
    else Debug("continuous profile not taken: %s", s.error_message().c_str());
  };
  Track(call);
  call->rpc = impl_->profiles->PrepareAsyncExport(&call->ctx, *request, &impl_->cq);
  call->rpc->StartCall();
  call->rpc->Finish(&call->resp, &call->status, call);
  Debug("continuous profile: %zu samples", samples);
}

bool Agent::Exit(const ExitInfo& exit, std::chrono::milliseconds timeout) {
  struct Waiter {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    bool ok = false;
  };
  auto waiter = std::make_shared<Waiter>();
  auto finish = [waiter](bool ok = false) {
    std::lock_guard<std::mutex> lock(waiter->mu);
    waiter->done = true;
    waiter->ok = ok;
    waiter->cv.notify_all();
  };
  bool posted = Post([this, exit, finish] {
    if (exited_ || stopping_ || impl_->nsolid == nullptr) return finish(false);
    exited_ = true;
    CancelTimer(metrics_timer_);
    // What was logged or traced on the way out goes first, and the
    // continuous profile's last windows.
    FlushTelemetry();
    if (continuous_) {
      std::unique_ptr<ContinuousProfiler> stopped = std::move(continuous_);
      SendContinuous(stopped->Stop(), 0);
    }
    ga::ExitEvent ev;
    Common(ev.mutable_common(), "", "exit");
    ev.mutable_body()->set_code(exit.code);
    if (!exit.signal.empty()) ev.mutable_body()->set_signal(exit.signal);
    if (!exit.error_message.empty() || !exit.error_stack.empty()) {
      ev.mutable_body()->mutable_error()->set_message(exit.error_message);
      ev.mutable_body()->mutable_error()->set_stack(exit.error_stack);
    }
    auto* call = new UnaryCall<ga::EventResponse>(this);
    call->done = [finish](const grpc::Status& s) { finish(s.ok()); };
    Track(call);
    call->rpc = impl_->nsolid->PrepareAsyncExportExit(&call->ctx, ev, &impl_->cq);
    call->rpc->StartCall();
    call->rpc->Finish(&call->resp, &call->status, call);
  });
  if (!posted) return false;
  std::unique_lock<std::mutex> lock(waiter->mu);
  waiter->cv.wait_for(lock, timeout, [&] { return waiter->done; });
  return waiter->done && waiter->ok;
}

}  // namespace nsolid
