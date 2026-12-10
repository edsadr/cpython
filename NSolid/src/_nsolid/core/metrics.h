// The metrics N|Solid's agent for Python sends that neither N|Solid's agent
// for Node.js nor Python's OpenTelemetry instrumentation has: the GIL's.
// otlp.cc sends them by these names, kinds and units, and the N|Solid
// Console generates its catalog of them from this list, descriptions
// included. So a description is written for whoever reads the chart.
//
//   V(constant, name, kind, unit, value type, description)
//
// kind is kCounter (a cumulative sum since the process started) or kGauge;
// value type is kInt or kDouble. The description is one or more adjacent
// string literals; it names other metrics as the agent sends them
// (cpython.gil.acquisitions).
#pragma once

namespace nsolid {

enum class MetricKind { kCounter, kGauge };
enum class MetricValue { kInt, kDouble };

struct MetricInfo {
  const char* name;
  MetricKind kind;
  const char* unit;
  MetricValue value;
  const char* description;
};

// clang-format off
#define NSOLID_PYTHON_METRICS(V)                                                     \
  V(kGilAcquisitions, "cpython.gil.acquisitions", kCounter, "{acquisition}", kInt,   \
    "Times a thread took the main interpreter's GIL since the process started. "     \
    "Only N|Solid's build of CPython sends it.")                                     \
  V(kGilContendedAcquisitions, "cpython.gil.contended_acquisitions", kCounter,       \
    "{acquisition}", kInt,                                                           \
    "Times a thread took the GIL after waiting for another thread to drop it, "      \
    "since the process started. A large share of cpython.gil.acquisitions means "    \
    "threads queue for the GIL. Only N|Solid's build of CPython sends it.")          \
  V(kGilForcedSwitches, "cpython.gil.forced_switches", kCounter, "{switch}", kInt,   \
    "Times a waiting thread asked the GIL's holder to drop it, since the process "   \
    "started: the holder ran longer than the switch interval (5 ms by default). "    \
    "Only N|Solid's build of CPython sends it.")                                     \
  V(kGilWaitTime, "cpython.gil.wait_time", kCounter, "s", kDouble,                   \
    "Seconds threads spent waiting for the GIL since the process started, all "      \
    "threads added up. Per second it is the share of time spent waiting, which "     \
    "passes 100% when several threads wait at once. Only N|Solid's build of "        \
    "CPython sends it.")                                                             \
  V(kGilHoldTime, "cpython.gil.hold_time", kCounter, "s", kDouble,                   \
    "Seconds threads held the GIL since the process started. Per second it is the "  \
    "share of time Python code ran; near 100% means the interpreter is the "         \
    "bottleneck, whatever the cores. Only N|Solid's build of CPython sends it.")     \
  V(kGilEnabled, "cpython.gil.enabled", kGauge, "1", kInt,                           \
    "Whether a free-threaded build's GIL is on: 0 while its threads run Python "     \
    "code at once, 1 once an extension that doesn't declare it can run without the " \
    "GIL has turned it on, for the rest of the process. The GIL's counters "         \
    "(cpython.gil.*) come only from then on. Only free-threaded builds (3.14t, "     \
    "3.15t) send it.")
// clang-format on

#define V(constant, name, kind, unit, value, description) \
  inline constexpr MetricInfo constant{name, MetricKind::kind, unit, MetricValue::value, description};
NSOLID_PYTHON_METRICS(V)
#undef V

}  // namespace nsolid
