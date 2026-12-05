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

std::shared_ptr<grpc::Channel> MakeChannel(const Endpoint& endpoint, const Config& config,
                                           const std::string& user_agent);

}  // namespace nsolid
