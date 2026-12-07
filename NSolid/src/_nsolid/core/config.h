// The agent's configuration. It starts from what the Python side reads (the
// NSOLID_* environment, pyproject.toml, nsolid.start()) and changes by JSON
// merge patch: from Python, or from the Console's reconfigure command. A key
// set to null goes back to its default.
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace grpcagent {
class ReconfigureBody;
}

namespace nsolid {

struct Config {
  // Where the Console is. NSOLID_SAAS wins over NSOLID_GRPC.
  std::string grpc;
  std::string saas;
  bool grpc_insecure = false;
  std::string grpc_certs;        // a CA bundle, PEM
  std::string grpc_client_cert;  // mutual TLS, PEM files
  std::string grpc_client_key;
  std::string grpc_keylog_file;  // TLS key log, for debugging

  // Who the process is.
  std::string app = "untitled application";
  std::string app_version;
  std::string hostname;  // empty: the host's name
  std::string env = "prod";
  std::vector<std::string> tags;

  // What the agent does: ReconfigureBody's fields.
  uint64_t blocked_loop_threshold = 200;  // ms
  uint64_t interval = 5000;               // ms between metrics
  bool pause_metrics = false;
  bool promise_tracking = false;
  bool redact_snapshots = false;
  std::string statsd;
  std::string statsd_bucket = "nsolid.${env}.${app}.${hostname}.${shortId}";
  std::string statsd_tags;
  bool tracing_enabled = false;
  uint32_t tracing_modules_blacklist = 0;
  bool cont_cpu_profile = false;
  // N|Solid's contCpuProfileInterval: here, ms between continuous profile
  // exports (at least 1000).
  uint64_t cont_cpu_profile_interval = 30000;
  bool assets_enabled = true;
  double trace_sample_rate = 1.0;
  bool source_code_enabled = true;
  // The Console's own settings, for this agent alone.
  uint64_t gil_hold_threshold = 200;  // ms one thread holds the GIL while others wait
  bool asyncio_tracking = true;  // time asyncio's callbacks and its loop's idle time

  bool disable_snapshots = false;
};

// One key of a merge patch and its value; monostate is null.
using PatchValue =
    std::variant<std::monostate, bool, int64_t, double, std::string, std::vector<std::string>>;
using Patch = std::vector<std::pair<std::string, PatchValue>>;

// Applies a merge patch. Unknown keys are ignored, as N|Solid ignores them;
// a known key with a value of the wrong type fails the whole patch.
bool ApplyPatch(Config* config, const Patch& patch, std::string* error);

// The Console's reconfigure: the fields it sets change; an empty tags list
// leaves the tags alone.
void ApplyReconfigure(Config* config, const grpcagent::ReconfigureBody& body);

// The whole configuration, as an ExportReconfigure reports it.
void ToReconfigure(const Config& config, grpcagent::ReconfigureBody* body);

}  // namespace nsolid
