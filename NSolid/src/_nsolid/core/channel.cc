#include "core/channel.h"

#include <grpcpp/grpcpp.h>
#include <grpcpp/security/credentials.h>
#include <grpcpp/security/tls_certificate_provider.h>
#include <grpcpp/security/tls_credentials_options.h>
#include <grpcpp/version_info.h>
#include <limits.h>
#include <unistd.h>

#include <cstdlib>
#include <fstream>
#include <sstream>

#include "core/log.h"

// gRPC 1.80 takes a provider for the root certificates and another for the
// client's; earlier versions, such as the 1.51 of system packages, one for both.
#if GRPC_CPP_VERSION_MAJOR > 1 || GRPC_CPP_VERSION_MINOR >= 80
#define NSOLID_TLS_SPLIT_PROVIDERS 1
#endif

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

// TLS whose files are read again every options.cert_refresh_s, with the
// session keys logged when asked. Empty roots: the system's CA certificates.
// The server's name is checked against its certificate, as SslCredentials does.
std::shared_ptr<grpc::ChannelCredentials> WatchedTlsCredentials(const std::string& roots,
                                                                const std::string& cert,
                                                                const std::string& key,
                                                                const ChannelOptions& options) {
  namespace ge = grpc::experimental;
  using Watcher = ge::FileWatcherCertificateProvider;
  ge::TlsChannelCredentialsOptions tls;
  const unsigned every = options.cert_refresh_s;
#ifdef NSOLID_TLS_SPLIT_PROVIDERS
  if (!roots.empty()) tls.set_root_certificate_provider(std::make_shared<Watcher>(roots, every));
  if (!cert.empty()) {
    tls.set_identity_certificate_provider(std::make_shared<Watcher>(key, cert, every));
  }
#else
  if (!roots.empty() || !cert.empty()) {
    tls.set_certificate_provider(std::make_shared<Watcher>(key, cert, roots, every));
    if (!roots.empty()) tls.watch_root_certs();
    if (!cert.empty()) tls.watch_identity_key_cert_pairs();
  }
#endif
  if (!options.keylog_path.empty()) tls.set_tls_session_key_log_file_path(options.keylog_path);
  return ge::TlsCredentials(tls);
}

}  // namespace

ChannelOptions ReadChannelOptions(const Config& config, const std::string& user_agent) {
  ChannelOptions options;
  options.user_agent = user_agent;
  const std::string& keylog = config.grpc_keylog_file;
  if (!keylog.empty() && keylog != "0") {
    // Absolute, so a chdir() later doesn't move it.
    char cwd[PATH_MAX];
    std::string dir = getcwd(cwd, sizeof(cwd)) != nullptr ? cwd : ".";
    options.keylog_path = dir + "/nsolid-tls-keylog-" + std::to_string(getpid()) + ".log";
    unlink(options.keylog_path.c_str());
    Debug("TLS session keys go to %s", options.keylog_path.c_str());
  }
  if (const char* v = getenv("NSOLID_TEST_CERT_REFRESH")) {
    long seconds = strtol(v, nullptr, 10);
    if (seconds > 0 && seconds <= 3600) options.cert_refresh_s = static_cast<unsigned>(seconds);
  }
  return options;
}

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
                                           const ChannelOptions& options) {
  grpc::ChannelArguments args;
  args.SetString(GRPC_ARG_PRIMARY_USER_AGENT_STRING, options.user_agent);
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
    // The files are checked once here, so a bad path falls back with a
    // warning instead of failing every handshake.
    std::string pem, roots, cert, key;
    if (!config.grpc_certs.empty()) {
      if (ReadPem(config.grpc_certs, &pem)) {
        roots = config.grpc_certs;
      } else {
        Warn("can't read the CA bundle in NSOLID_GRPC_CERTS (%s); using the system's",
             config.grpc_certs.c_str());
      }
    }
    const bool has_cert = !config.grpc_client_cert.empty();
    const bool has_key = !config.grpc_client_key.empty();
    if (has_cert != has_key) {
      Warn("NSOLID_GRPC_CLIENT_CERT and NSOLID_GRPC_CLIENT_KEY go together; "
           "connecting without a client certificate");
    } else if (has_cert) {
      if (ReadPem(config.grpc_client_cert, &pem) && ReadPem(config.grpc_client_key, &pem)) {
        cert = config.grpc_client_cert;
        key = config.grpc_client_key;
      } else {
        Warn("can't read the client certificate or key; connecting without them");
      }
    }
    if (!cert.empty() || !options.keylog_path.empty()) {
      creds = WatchedTlsCredentials(roots, cert, key, options);
    } else {
      grpc::SslCredentialsOptions ssl;
      if (!roots.empty()) ReadPem(roots, &ssl.pem_root_certs);
      creds = grpc::SslCredentials(ssl);
    }
  }
  Debug("connecting to %s (%s)", endpoint.target.c_str(), endpoint.tls ? "TLS" : "plaintext");
  return grpc::CreateCustomChannel(endpoint.target, creds, args);
}

}  // namespace nsolid
