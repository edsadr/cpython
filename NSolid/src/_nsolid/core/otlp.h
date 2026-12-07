// Metrics as OTLP, named as N|Solid's gRPC agent names them where the
// Console already has the metric (cpuPercent, rss, gcCount), and by
// OpenTelemetry's semantic conventions for what only Python has
// (cpython.gc.*, process.thread.count).
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "core/process.h"

namespace opentelemetry::proto::metrics::v1 {
class ResourceMetrics;
}
namespace opentelemetry::proto::resource::v1 {
class Resource;
}

namespace nsolid {

// Who sends: the OTLP resource of every export.
struct ResourceInfo {
  std::string app;
  std::string app_version;
  std::string agent_id;
  std::string hostname;
  std::string runtime_name;
  std::string runtime_version;
  std::string runtime_description;
  std::string agent_version;
  uint32_t pid = 0;
  std::vector<std::string> tags;
};

void FillResource(const ResourceInfo& info, opentelemetry::proto::resource::v1::Resource* out);

// CPython's garbage collector, per generation; running totals.
struct GcSample {
  bool present = false;
  uint64_t collections[3] = {0, 0, 0};
  uint64_t collected[3] = {0, 0, 0};
  uint64_t uncollectable[3] = {0, 0, 0};
  // Pauses since the previous sample, in microseconds.
  std::vector<double> pauses_us;
};

// The fork's GIL statistics, running totals; absent on stock CPython.
struct GilSample {
  bool present = false;
  uint64_t acquisitions = 0, contended = 0, forced = 0;
  uint64_t wait_ns = 0, hold_ns = 0;
  // A free-threaded build's: 1 while the GIL is on, 0 while it is off. -1 in
  // a build with a GIL, where it is always on.
  int enabled = -1;
};

// The main thread's asyncio loop: running totals, and the share of the last
// interval it spent waiting in select(); absent without one.
struct LoopSample {
  bool present = false;
  uint64_t idle_ns = 0;
  uint64_t iterations = 0;
  double idle_share = -1;  // 0 to 1; below 0 before there is an interval
};

struct MetricsInput {
  const ResourceInfo* resource = nullptr;
  const HostInfo* host = nullptr;
  const ProcessSample* now = nullptr;
  const ProcessSample* prev = nullptr;  // for the CPU percentages; may be null
  uint64_t start_unix_ns = 0;           // when the running totals began
  const GcSample* gc = nullptr;
  const GilSample* gil = nullptr;
  const LoopSample* loop = nullptr;
  std::string scope_version;
};

void BuildMetrics(const MetricsInput& in, opentelemetry::proto::metrics::v1::ResourceMetrics* out);

// The median and the 99th percentile, as N|Solid's summaries carry them.
std::pair<double, double> MedianAndP99(std::vector<double> values);

}  // namespace nsolid
