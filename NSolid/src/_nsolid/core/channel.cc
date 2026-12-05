#include "core/channel.h"

#include <grpcpp/grpcpp.h>
#include <grpcpp/security/credentials.h>

#include <fstream>
#include <sstream>

#include "core/log.h"

namespace nsolid {

namespace {

bool ReadPem(const std::string& path, std::string* out) {
  std::ifstream f(path);
  if (!f) return false;
  std::stringstream ss;
  ss << f.rdbuf();
  *out = ss.str();
  return !out->empty();
}

}  // namespace

bool ResolveEndpoint(const Config& config, Endpoint* out, std::string* error) {
  if (!config.saas.empty()) {
    const std::string& s = config.saas;
    size_t dot = s.find('.', 40);
    if (s.size() < 40 || dot == std::string::npos || dot - 40 != 36) {
      *error = "NSOLID_SAAS is not a valid token";
      return false;
    }
    std::string id = s.substr(40, 36);
    out->saas = s;
    if (s.find("staging") != std::string::npos) {
      out->target = id + ".grpc.staging.nodesource.io:443";
      out->tls = true;
    } else if (s.find("testing") != std::string::npos) {
      out->target = s.substr(s.rfind('.') + 1);
      out->tls = !config.grpc_insecure;
    } else {
      out->target = id + ".grpc.nodesource.io:443";
      out->tls = true;
    }
    return true;
  }
  if (!config.grpc.empty()) {
    out->target = config.grpc;
    out->tls = !config.grpc_insecure;
    return true;
  }
  *error = "neither NSOLID_GRPC nor NSOLID_SAAS is set";
  return false;
}

std::shared_ptr<grpc::Channel> MakeChannel(const Endpoint& endpoint, const Config& config,
                                           const std::string& user_agent) {
  grpc::ChannelArguments args;
  args.SetString(GRPC_ARG_PRIMARY_USER_AGENT_STRING, user_agent);
  args.SetMaxSendMessageSize(-1);
  args.SetMaxReceiveMessageSize(64 * 1024 * 1024);
  // Reconnect like N|Solid's agent: quickly at first, then at most a minute apart.
  args.SetInt(GRPC_ARG_INITIAL_RECONNECT_BACKOFF_MS, 500);
  args.SetInt(GRPC_ARG_MAX_RECONNECT_BACKOFF_MS, 60000);
  args.SetInt(GRPC_ARG_KEEPALIVE_TIME_MS, 60000);
  args.SetInt(GRPC_ARG_KEEPALIVE_TIMEOUT_MS, 20000);

  std::shared_ptr<grpc::ChannelCredentials> creds;
  if (!endpoint.tls) {
    creds = grpc::InsecureChannelCredentials();
  } else {
    grpc::SslCredentialsOptions ssl;
    if (!config.grpc_certs.empty() && !ReadPem(config.grpc_certs, &ssl.pem_root_certs)) {
      Warn("can't read the CA bundle in NSOLID_GRPC_CERTS (%s); using the system's",
           config.grpc_certs.c_str());
    }
    const bool cert = !config.grpc_client_cert.empty(), key = !config.grpc_client_key.empty();
    if (cert != key) {
      Warn("NSOLID_GRPC_CLIENT_CERT and NSOLID_GRPC_CLIENT_KEY go together; "
           "connecting without a client certificate");
    } else if (cert) {
      if (!ReadPem(config.grpc_client_cert, &ssl.pem_cert_chain) ||
          !ReadPem(config.grpc_client_key, &ssl.pem_private_key)) {
        Warn("can't read the client certificate or key; connecting without them");
        ssl.pem_cert_chain.clear();
        ssl.pem_private_key.clear();
      }
    }
    creds = grpc::SslCredentials(ssl);
  }
  Debug("connecting to %s (%s)", endpoint.target.c_str(), endpoint.tls ? "TLS" : "plaintext");
  return grpc::CreateCustomChannel(endpoint.target, creds, args);
}

}  // namespace nsolid
