#include "core/crash.h"

#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <sstream>

#include "core/log.h"

namespace nsolid {

bool ParseCrashRecord(const std::string& text, CrashRecord* out) {
  std::istringstream in(text);
  std::string line;
  if (!std::getline(in, line) || line != "nsolid-crash 1") return false;
  while (std::getline(in, line)) {
    if (line == "stack") {
      std::ostringstream rest;
      rest << in.rdbuf();
      out->stack = rest.str();
      return !out->agent_id.empty() && out->signal > 0;
    }
    size_t sp = line.find(' ');
    if (sp == std::string::npos) continue;
    std::string key = line.substr(0, sp), value = line.substr(sp + 1);
    if (key == "agent") {
      out->agent_id = value;
    } else if (key == "pid") {
      out->pid = static_cast<uint32_t>(strtoul(value.c_str(), nullptr, 10));
    } else if (key == "signal") {
      char* end = nullptr;
      out->signal = static_cast<int>(strtol(value.c_str(), &end, 10));
      if (end != nullptr && *end == ' ') out->signal_name = end + 1;
    } else if (key == "time") {
      out->time_ms = strtoull(value.c_str(), nullptr, 10);
    } else if (key == "message") {
      out->message = value;
    }
  }
  return false;  // cut short: written while the process died
}

std::string OpenCrashDir(int* fd) {
  *fd = -1;
  const char* tmp = getenv("TMPDIR");
  std::string dir = (tmp != nullptr && *tmp == '/') ? tmp : "/tmp";
  while (dir.size() > 1 && dir.back() == '/') dir.pop_back();
  dir += "/nsolid-" + std::to_string(getuid());
  if (mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) {
    Debug("no crash records: can't make %s", dir.c_str());
    return {};
  }
  int d = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  struct stat st;
  if (d < 0 || fstat(d, &st) != 0 || st.st_uid != getuid() || (st.st_mode & 077) != 0) {
    Warn("not keeping crash records in %s: it must be a directory of this user's, "
         "closed to others", dir.c_str());
    if (d >= 0) close(d);
    return {};
  }
  *fd = d;
  return dir;
}

std::vector<std::string> LeftoverCrashRecords(const std::string& dir,
                                              const std::string& own_agent_id) {
  std::vector<std::string> out;
  DIR* d = opendir(dir.c_str());
  if (d == nullptr) return out;
  const std::string prefix = "crash-", suffix = ".txt";
  while (struct dirent* e = readdir(d)) {
    std::string name = e->d_name;
    if (name.size() <= prefix.size() + suffix.size() || name.compare(0, prefix.size(), prefix) ||
        name.compare(name.size() - suffix.size(), suffix.size(), suffix))
      continue;
    // crash-<agent id>-<pid>.txt
    size_t dash = name.rfind('-');
    if (dash <= prefix.size()) continue;
    pid_t pid = static_cast<pid_t>(strtol(name.c_str() + dash + 1, nullptr, 10));
    if (pid <= 0) continue;
    // This process's own record: it is in the signal handler, sending it.
    if (name.compare(prefix.size(), dash - prefix.size(), own_agent_id) == 0) continue;
    // Still alive: it is writing the record, or waiting for the Console. A
    // record with this process's pid but another agent's is from a process
    // before it, such as a container's pid 1 before a restart.
    if (pid != getpid() && (kill(pid, 0) == 0 || errno == EPERM)) continue;
    out.push_back(name);
  }
  closedir(d);
  return out;
}

}  // namespace nsolid
