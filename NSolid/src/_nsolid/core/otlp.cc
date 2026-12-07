#include "core/otlp.h"

#include <algorithm>
#include <cmath>

#include "opentelemetry/proto/metrics/v1/metrics.pb.h"
#include "opentelemetry/proto/resource/v1/resource.pb.h"

namespace nsolid {

namespace m = opentelemetry::proto::metrics::v1;
namespace c = opentelemetry::proto::common::v1;

namespace {

void Str(google::protobuf::RepeatedPtrField<c::KeyValue>* attrs, const std::string& k,
         const std::string& v) {
  auto* kv = attrs->Add();
  kv->set_key(k);
  kv->mutable_value()->set_string_value(v);
}

void Int(google::protobuf::RepeatedPtrField<c::KeyValue>* attrs, const std::string& k,
         int64_t v) {
  auto* kv = attrs->Add();
  kv->set_key(k);
  kv->mutable_value()->set_int_value(v);
}

class Builder {
 public:
  Builder(m::ScopeMetrics* scope, uint64_t now, uint64_t start)
      : scope_(scope), now_(now), start_(start) {}

  m::NumberDataPoint* Gauge(const char* name, const char* unit, const char* description = "") {
    auto* metric = New(name, unit, description);
    auto* p = metric->mutable_gauge()->add_data_points();
    p->set_time_unix_nano(now_);
    return p;
  }

  m::NumberDataPoint* Counter(const char* name, const char* unit, const char* description = "") {
    auto* metric = New(name, unit, description);
    auto* sum = metric->mutable_sum();
    sum->set_aggregation_temporality(m::AGGREGATION_TEMPORALITY_CUMULATIVE);
    sum->set_is_monotonic(true);
    auto* p = sum->add_data_points();
    p->set_start_time_unix_nano(start_);
    p->set_time_unix_nano(now_);
    return p;
  }

  // One cumulative sum with a point per attribute value.
  m::Sum* Sum(const char* name, const char* unit, const char* description) {
    auto* sum = New(name, unit, description)->mutable_sum();
    sum->set_aggregation_temporality(m::AGGREGATION_TEMPORALITY_CUMULATIVE);
    sum->set_is_monotonic(true);
    return sum;
  }

  m::NumberDataPoint* Point(m::Sum* sum) {
    auto* p = sum->add_data_points();
    p->set_start_time_unix_nano(start_);
    p->set_time_unix_nano(now_);
    return p;
  }

  m::SummaryDataPoint* Summary(const char* name, const char* unit) {
    auto* p = New(name, unit, "")->mutable_summary()->add_data_points();
    p->set_start_time_unix_nano(start_);
    p->set_time_unix_nano(now_);
    return p;
  }

 private:
  m::Metric* New(const char* name, const char* unit, const char* description) {
    auto* metric = scope_->add_metrics();
    metric->set_name(name);
    metric->set_unit(unit);
    if (*description) metric->set_description(description);
    return metric;
  }

  m::ScopeMetrics* scope_;
  uint64_t now_, start_;
};

// The main interpreter is thread 0, as N|Solid's main thread is.
void MainThread(google::protobuf::RepeatedPtrField<c::KeyValue>* attrs) {
  Int(attrs, "thread.id", 0);
  Str(attrs, "thread.name", "main");
}

}  // namespace

void FillResource(const ResourceInfo& r, opentelemetry::proto::resource::v1::Resource* out) {
  auto* a = out->mutable_attributes();
  Str(a, "service.name", r.app);
  if (!r.app_version.empty()) Str(a, "service.version", r.app_version);
  Str(a, "service.instance.id", r.agent_id);
  Str(a, "host.name", r.hostname);
  Int(a, "process.pid", r.pid);
  Str(a, "process.runtime.name", r.runtime_name);
  Str(a, "process.runtime.version", r.runtime_version);
  if (!r.runtime_description.empty()) Str(a, "process.runtime.description", r.runtime_description);
  Str(a, "telemetry.sdk.name", "nsolid");
  Str(a, "telemetry.sdk.language", "python");
  Str(a, "telemetry.sdk.version", r.agent_version);
}

std::pair<double, double> MedianAndP99(std::vector<double> v) {
  if (v.empty()) return {0, 0};
  std::sort(v.begin(), v.end());
  auto at = [&](double q) {
    size_t i = static_cast<size_t>(std::ceil(q * v.size())) - 1;
    return v[std::min(i, v.size() - 1)];
  };
  return {at(0.5), at(0.99)};
}

void BuildMetrics(const MetricsInput& in, m::ResourceMetrics* out) {
  FillResource(*in.resource, out->mutable_resource());
  auto* scope = out->add_scope_metrics();
  scope->mutable_scope()->set_name("nsolid");
  scope->mutable_scope()->set_version(in.scope_version);
  const ProcessSample& s = *in.now;
  Builder b(scope, s.time_unix_ns, in.start_unix_ns);

  // The process, as N|Solid's agent reports it.
  b.Counter("uptime", "s")->set_as_int(static_cast<int64_t>(s.uptime_s));
  if (s.system_uptime_s) b.Counter("systemUptime", "s")->set_as_int(s.system_uptime_s);
  if (s.total_mem) {
    b.Gauge("freeMem", "byte")->set_as_int(s.free_mem);
    b.Gauge("totalMem", "byte")->set_as_int(s.total_mem);
  }
  b.Gauge("rss", "byte")->set_as_int(s.rss);
  b.Counter("blockInputOpCount", "")->set_as_int(s.block_in);
  b.Counter("blockOutputOpCount", "")->set_as_int(s.block_out);
  b.Counter("ctxSwitchInvoluntaryCount", "")->set_as_int(s.ctx_involuntary);
  b.Counter("ctxSwitchVoluntaryCount", "")->set_as_int(s.ctx_voluntary);
  b.Counter("ipcReceivedCount", "")->set_as_int(s.ipc_received);
  b.Counter("ipcSentCount", "")->set_as_int(s.ipc_sent);
  b.Counter("pageFaultHardCount", "")->set_as_int(s.major_faults);
  b.Counter("pageFaultSoftCount", "")->set_as_int(s.minor_faults);
  b.Counter("signalCount", "")->set_as_int(s.signals);
  b.Counter("swapCount", "")->set_as_int(s.swaps);
  b.Gauge("load1m", "")->set_as_double(s.load[0]);
  b.Gauge("load5m", "")->set_as_double(s.load[1]);
  b.Gauge("load15m", "")->set_as_double(s.load[2]);
  // Percent of one core since the previous sample, as N|Solid computes it.
  if (in.prev != nullptr && s.mono_ns > in.prev->mono_ns) {
    double wall = static_cast<double>(s.mono_ns - in.prev->mono_ns) / 1e9;
    double user = std::max(0.0, s.cpu_user_s - in.prev->cpu_user_s) / wall * 100;
    double sys = std::max(0.0, s.cpu_system_s - in.prev->cpu_system_s) / wall * 100;
    b.Gauge("cpuUserPercent", "")->set_as_double(user);
    b.Gauge("cpuSystemPercent", "")->set_as_double(sys);
    b.Gauge("cpuPercent", "")->set_as_double(user + sys);
  }

  // What only Python has, or what N|Solid doesn't report, by OpenTelemetry's names.
  auto* cpu = b.Sum("process.cpu.time", "s", "");
  {
    auto* p = b.Point(cpu);
    Str(p->mutable_attributes(), "cpu.mode", "user");
    p->set_as_double(s.cpu_user_s);
    p = b.Point(cpu);
    Str(p->mutable_attributes(), "cpu.mode", "system");
    p->set_as_double(s.cpu_system_s);
  }
  b.Gauge("process.memory.virtual", "By")->set_as_int(s.vms);
  if (s.threads) b.Gauge("process.thread.count", "")->set_as_int(s.threads);
  if (s.has_fds) b.Gauge("process.open_file_descriptor.count", "")->set_as_int(s.fds);

  if (in.gc != nullptr && in.gc->present) {
    const GcSample& gc = *in.gc;
    auto* collections = b.Sum("cpython.gc.collections", "{collection}",
                              "The number of times a generation was collected.");
    auto* collected = b.Sum("cpython.gc.collected_objects", "{object}",
                            "The number of objects collected.");
    auto* uncollectable = b.Sum("cpython.gc.uncollectable_objects", "{object}",
                                "The number of objects found to be uncollectable.");
    uint64_t total = 0;
    for (int g = 0; g < 3; g++) {
      total += gc.collections[g];
      auto* p = b.Point(collections);
      Int(p->mutable_attributes(), "cpython.gc.generation", g);
      p->set_as_int(gc.collections[g]);
      p = b.Point(collected);
      Int(p->mutable_attributes(), "cpython.gc.generation", g);
      p->set_as_int(gc.collected[g]);
      p = b.Point(uncollectable);
      Int(p->mutable_attributes(), "cpython.gc.generation", g);
      p->set_as_int(gc.uncollectable[g]);
    }
    // The Console's own GC columns for the main interpreter: every
    // collection, the full (oldest-generation) ones, and their pauses.
    auto* p = b.Counter("gcCount", "");
    MainThread(p->mutable_attributes());
    p->set_as_int(total);
    p = b.Counter("gcFullCount", "");
    MainThread(p->mutable_attributes());
    p->set_as_int(gc.collections[2]);
    auto* sp = b.Summary("gcDurUs", "us");
    MainThread(sp->mutable_attributes());
    auto [median, p99] = MedianAndP99(gc.pauses_us);
    sp->set_count(gc.pauses_us.size());
    double sum = 0;
    for (double d : gc.pauses_us) sum += d;
    sp->set_sum(sum);
    auto* q = sp->add_quantile_values();
    q->set_quantile(0.5);
    q->set_value(median);
    q = sp->add_quantile_values();
    q->set_quantile(0.99);
    q->set_value(p99);
  }

  // The main thread's asyncio loop, under N|Solid's names for its own loop.
  if (in.loop != nullptr && in.loop->present) {
    const LoopSample& l = *in.loop;
    auto* p = b.Gauge("loopIdleTime", "ns");
    MainThread(p->mutable_attributes());
    p->set_as_int(static_cast<int64_t>(l.idle_ns));
    p = b.Counter("loopIterations", "");
    MainThread(p->mutable_attributes());
    p->set_as_int(static_cast<int64_t>(l.iterations));
    if (l.idle_share >= 0) {
      p = b.Gauge("loopIdlePercent", "");
      MainThread(p->mutable_attributes());
      p->set_as_double(l.idle_share * 100);
      p = b.Gauge("loopUtilization", "");
      MainThread(p->mutable_attributes());
      p->set_as_double(1 - l.idle_share);
    }
  }

  // A free-threaded build runs without the GIL until an extension that
  // doesn't declare it can turns it on, for good.
  if (in.gil != nullptr && in.gil->enabled >= 0) {
    b.Gauge("cpython.gil.enabled", "1",
            "Whether the free-threaded build's GIL is on: 1, or 0 while threads run without it.")
        ->set_as_int(in.gil->enabled);
  }

  if (in.gil != nullptr && in.gil->present) {
    const GilSample& g = *in.gil;
    b.Counter("cpython.gil.acquisitions", "{acquisition}",
              "Times a thread took the main interpreter's GIL.")
        ->set_as_int(g.acquisitions);
    b.Counter("cpython.gil.contended_acquisitions", "{acquisition}",
              "Times a thread took the GIL after waiting for another thread.")
        ->set_as_int(g.contended);
    b.Counter("cpython.gil.forced_switches", "{switch}",
              "Times a thread asked the GIL's holder to drop it.")
        ->set_as_int(g.forced);
    b.Counter("cpython.gil.wait_time", "s", "Time threads waited for the GIL.")
        ->set_as_double(static_cast<double>(g.wait_ns) / 1e9);
    b.Counter("cpython.gil.hold_time", "s", "Time threads held the GIL.")
        ->set_as_double(static_cast<double>(g.hold_ns) / 1e9);
  }
}

}  // namespace nsolid
