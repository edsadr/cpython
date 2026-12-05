// Where the agent connects, and how: NSOLID_GRPC or NSOLID_SAAS, read the
// way N|Solid's gRPC agent reads them.
#pragma once

#include <memory>
#include <string>

#include "core/config.h"

namespace grpc {
class Channel;
}

namespace nsolid {

struct Endpoint {
  std::string target;  // host:port
  bool tls = true;
  std::string saas;    // sent whole as nsolid-saas metadata, when set
};

// NSOLID_SAAS is <40-character key><36-character id>.<host>:<port>. With
// "staging" anywhere in it, the agent dials <id>.grpc.staging.nodesource.io;
// else with "testing", what follows the last dot (the only SaaS form that
// honors NSOLID_GRPC_INSECURE); else <id>.grpc.nodesource.io, over TLS.
bool ResolveEndpoint(const Config& config, Endpoint* out, std::string* error);

// What the channel takes from the process rather than the configuration,
// settled once when the agent is created.
struct ChannelOptions {
  std::string user_agent;
  // NSOLID_GRPC_KEYLOG set and not "0": TLS session keys go to
  // nsolid-tls-keylog-<pid>.log in the directory the process started in, as
  // N|Solid writes them, for Wireshark. Never in production.
  std::string keylog_path;
  // How often a client certificate and the CA bundle are read again, so a
  // renewed certificate is used from the next connection: every minute, as
  // N|Solid does. NSOLID_TEST_CERT_REFRESH (seconds) shortens it for tests.
  unsigned cert_refresh_s = 60;
};

// Reads the process's side of ChannelOptions. Removes a key log left by an
// earlier process with the same pid. Call on the thread that starts the agent.
ChannelOptions ReadChannelOptions(const Config& config, const std::string& user_agent);

std::shared_ptr<grpc::Channel> MakeChannel(const Endpoint& endpoint, const Config& config,
                                           const ChannelOptions& options);

}  // namespace nsolid
