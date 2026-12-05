// Crash records: what py/crash.cc's signal handler writes when the process
// dies of SIGSEGV, SIGBUS, SIGFPE, SIGILL or SIGABRT, kept in a spool
// directory until the Console has the exit event. A record the dying process
// couldn't send goes up at the next start of any agent with the same spool,
// in the name of the agent that crashed.
//
// The format is text, one "key value" line each, then "stack" and the
// traceback to the end of the file:
//
//   nsolid-crash 1
//   agent 3f0c...
//   pid 4242
//   signal 11 SIGSEGV
//   time 1733400000000
//   message Segmentation fault (SIGSEGV) at 0x0 in thread 4242 (python3)
//   stack
//   Traceback (most recent call last):
//     File "/app/main.py", line 3, in <module>
//   SIGSEGV: Segmentation fault at 0x0
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace nsolid {

struct CrashRecord {
  std::string agent_id;
  uint32_t pid = 0;
  int signal = 0;
  std::string signal_name;
  uint64_t time_ms = 0;
  std::string message;
  std::string stack;
};

bool ParseCrashRecord(const std::string& text, CrashRecord* out);

// The spool: $TMPDIR/nsolid-<uid> (/tmp without TMPDIR), made 0700 if
// missing. One that isn't a directory of ours, or that others can write, is
// refused. Its path, or empty; *fd is an open descriptor on it, or -1.
std::string OpenCrashDir(int* fd);

// Records in dir whose process is gone, by file name ("crash-....txt"),
// leaving out own_agent_id's.
std::vector<std::string> LeftoverCrashRecords(const std::string& dir,
                                              const std::string& own_agent_id);

}  // namespace nsolid
