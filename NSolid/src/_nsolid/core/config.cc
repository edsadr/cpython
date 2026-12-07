#include "core/config.h"

#include <cmath>
#include <functional>
#include <map>

#include "reconfigure.pb.h"

namespace nsolid {

namespace {

struct Field {
  std::function<bool(Config*, const PatchValue&)> set;
};

template <typename T>
bool SetString(T Config::*member, Config* c, const PatchValue& v) {
  if (std::holds_alternative<std::monostate>(v)) {
    c->*member = Config{}.*member;
    return true;
  }
  if (auto* s = std::get_if<std::string>(&v)) {
    c->*member = *s;
    return true;
  }
  return false;
}

bool SetBool(bool Config::*member, Config* c, const PatchValue& v) {
  if (std::holds_alternative<std::monostate>(v)) {
    c->*member = Config{}.*member;
    return true;
  }
  if (auto* b = std::get_if<bool>(&v)) {
    c->*member = *b;
    return true;
  }
  return false;
}

template <typename T>
bool SetUnsigned(T Config::*member, Config* c, const PatchValue& v, bool positive) {
  if (std::holds_alternative<std::monostate>(v)) {
    c->*member = Config{}.*member;
    return true;
  }
  int64_t n;
  if (auto* i = std::get_if<int64_t>(&v)) {
    n = *i;
  } else if (auto* d = std::get_if<double>(&v); d && std::isfinite(*d) && std::floor(*d) == *d) {
    n = static_cast<int64_t>(*d);
  } else {
    return false;
  }
  if (n < 0 || (positive && n == 0)) return false;
  c->*member = static_cast<T>(n);
  return true;
}

bool SetRate(Config* c, const PatchValue& v) {
  if (std::holds_alternative<std::monostate>(v)) {
    c->trace_sample_rate = Config{}.trace_sample_rate;
    return true;
  }
  double d;
  if (auto* i = std::get_if<int64_t>(&v)) {
    d = static_cast<double>(*i);
  } else if (auto* f = std::get_if<double>(&v)) {
    d = *f;
  } else {
    return false;
  }
  if (!(d >= 0 && d <= 1)) return false;
  c->trace_sample_rate = d;
  return true;
}

bool SetTags(Config* c, const PatchValue& v) {
  if (std::holds_alternative<std::monostate>(v)) {
    c->tags.clear();
    return true;
  }
  if (auto* list = std::get_if<std::vector<std::string>>(&v)) {
    c->tags = *list;
    return true;
  }
  return false;
}

const std::map<std::string, Field>& Fields() {
  static const auto* fields = new std::map<std::string, Field>{
      {"grpc", {[](Config* c, const PatchValue& v) { return SetString(&Config::grpc, c, v); }}},
      {"saas", {[](Config* c, const PatchValue& v) { return SetString(&Config::saas, c, v); }}},
      {"grpcInsecure",
       {[](Config* c, const PatchValue& v) { return SetBool(&Config::grpc_insecure, c, v); }}},
      {"grpcCerts",
       {[](Config* c, const PatchValue& v) { return SetString(&Config::grpc_certs, c, v); }}},
      {"grpcClientCert",
       {[](Config* c, const PatchValue& v) {
         return SetString(&Config::grpc_client_cert, c, v);
       }}},
      {"grpcClientKey",
       {[](Config* c, const PatchValue& v) {
         return SetString(&Config::grpc_client_key, c, v);
       }}},
      {"grpcKeylogFile",
       {[](Config* c, const PatchValue& v) {
         return SetString(&Config::grpc_keylog_file, c, v);
       }}},
      {"app", {[](Config* c, const PatchValue& v) { return SetString(&Config::app, c, v); }}},
      {"appVersion",
       {[](Config* c, const PatchValue& v) { return SetString(&Config::app_version, c, v); }}},
      {"hostname",
       {[](Config* c, const PatchValue& v) { return SetString(&Config::hostname, c, v); }}},
      {"env", {[](Config* c, const PatchValue& v) { return SetString(&Config::env, c, v); }}},
      {"tags", {SetTags}},
      {"blockedLoopThreshold",
       {[](Config* c, const PatchValue& v) {
         return SetUnsigned(&Config::blocked_loop_threshold, c, v, true);
       }}},
      {"interval",
       {[](Config* c, const PatchValue& v) {
         return SetUnsigned(&Config::interval, c, v, true);
       }}},
      {"pauseMetrics",
       {[](Config* c, const PatchValue& v) { return SetBool(&Config::pause_metrics, c, v); }}},
      {"promiseTracking",
       {[](Config* c, const PatchValue& v) { return SetBool(&Config::promise_tracking, c, v); }}},
      {"redactSnapshots",
       {[](Config* c, const PatchValue& v) { return SetBool(&Config::redact_snapshots, c, v); }}},
      {"statsd", {[](Config* c, const PatchValue& v) { return SetString(&Config::statsd, c, v); }}},
      {"statsdBucket",
       {[](Config* c, const PatchValue& v) { return SetString(&Config::statsd_bucket, c, v); }}},
      {"statsdTags",
       {[](Config* c, const PatchValue& v) { return SetString(&Config::statsd_tags, c, v); }}},
      {"tracingEnabled",
       {[](Config* c, const PatchValue& v) { return SetBool(&Config::tracing_enabled, c, v); }}},
      {"tracingModulesBlacklist",
       {[](Config* c, const PatchValue& v) {
         return SetUnsigned(&Config::tracing_modules_blacklist, c, v, false);
       }}},
      {"contCpuProfile",
       {[](Config* c, const PatchValue& v) { return SetBool(&Config::cont_cpu_profile, c, v); }}},
      {"contCpuProfileInterval",
       {[](Config* c, const PatchValue& v) {
         return SetUnsigned(&Config::cont_cpu_profile_interval, c, v, true);
       }}},
      {"assetsEnabled",
       {[](Config* c, const PatchValue& v) { return SetBool(&Config::assets_enabled, c, v); }}},
      {"traceSampleRate", {SetRate}},
      {"sourceCodeEnabled",
       {[](Config* c, const PatchValue& v) {
         return SetBool(&Config::source_code_enabled, c, v);
       }}},
      {"gilHoldThreshold",
       {[](Config* c, const PatchValue& v) {
         return SetUnsigned(&Config::gil_hold_threshold, c, v, true);
       }}},
      {"asyncioTracking",
       {[](Config* c, const PatchValue& v) { return SetBool(&Config::asyncio_tracking, c, v); }}},
      {"disableSnapshots",
       {[](Config* c, const PatchValue& v) { return SetBool(&Config::disable_snapshots, c, v); }}},
  };
  return *fields;
}

}  // namespace

bool ApplyPatch(Config* config, const Patch& patch, std::string* error) {
  Config next = *config;
  for (const auto& [key, value] : patch) {
    auto it = Fields().find(key);
    if (it == Fields().end()) continue;
    if (!it->second.set(&next, value)) {
      if (error) *error = "invalid value for " + key;
      return false;
    }
  }
  *config = std::move(next);
  return true;
}

void ApplyReconfigure(Config* c, const grpcagent::ReconfigureBody& b) {
  if (b.has_blockedloopthreshold() && b.blockedloopthreshold() > 0)
    c->blocked_loop_threshold = b.blockedloopthreshold();
  if (b.has_interval() && b.interval() > 0) c->interval = b.interval();
  if (b.has_pausemetrics()) c->pause_metrics = b.pausemetrics();
  if (b.has_promisetracking()) c->promise_tracking = b.promisetracking();
  if (b.has_redactsnapshots()) c->redact_snapshots = b.redactsnapshots();
  if (b.has_statsd()) c->statsd = b.statsd();
  if (b.has_statsdbucket()) c->statsd_bucket = b.statsdbucket();
  if (b.has_statsdtags()) c->statsd_tags = b.statsdtags();
  if (b.tags_size() > 0) c->tags.assign(b.tags().begin(), b.tags().end());
  if (b.has_tracingenabled()) c->tracing_enabled = b.tracingenabled();
  if (b.has_tracingmodulesblacklist())
    c->tracing_modules_blacklist = b.tracingmodulesblacklist();
  if (b.has_contcpuprofile()) c->cont_cpu_profile = b.contcpuprofile();
  if (b.has_assetsenabled()) c->assets_enabled = b.assetsenabled();
  if (b.has_tracesamplerate() && b.tracesamplerate() >= 0 && b.tracesamplerate() <= 1)
    c->trace_sample_rate = b.tracesamplerate();
  if (b.has_sourcecodeenabled()) c->source_code_enabled = b.sourcecodeenabled();
  if (b.has_gilholdthreshold() && b.gilholdthreshold() > 0)
    c->gil_hold_threshold = b.gilholdthreshold();
  if (b.has_asynciotracking()) c->asyncio_tracking = b.asynciotracking();
}

void ToReconfigure(const Config& c, grpcagent::ReconfigureBody* b) {
  b->set_blockedloopthreshold(c.blocked_loop_threshold);
  b->set_interval(c.interval);
  b->set_pausemetrics(c.pause_metrics);
  b->set_promisetracking(c.promise_tracking);
  b->set_redactsnapshots(c.redact_snapshots);
  if (!c.statsd.empty()) b->set_statsd(c.statsd);
  b->set_statsdbucket(c.statsd_bucket);
  if (!c.statsd_tags.empty()) b->set_statsdtags(c.statsd_tags);
  for (const auto& t : c.tags) b->add_tags(t);
  b->set_tracingenabled(c.tracing_enabled);
  b->set_tracingmodulesblacklist(c.tracing_modules_blacklist);
  b->set_contcpuprofile(c.cont_cpu_profile);
  b->set_assetsenabled(c.assets_enabled);
  b->set_tracesamplerate(c.trace_sample_rate);
  b->set_sourcecodeenabled(c.source_code_enabled);
  b->set_gilholdthreshold(c.gil_hold_threshold);
  b->set_asynciotracking(c.asyncio_tracking);
  // ebpfProfiling stays unset: the agent doesn't run eBPF profiling itself.
}

}  // namespace nsolid
