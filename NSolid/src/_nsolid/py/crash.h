// The process's fatal signals: SIGSEGV, SIGBUS, SIGFPE, SIGILL and SIGABRT.
//
// The handler writes a crash record (core/crash.h) with the Python frames of
// the thread that crashed, read by unwind.c, and wakes a watcher thread,
// which has the agent send it as the exit event. It waits up to three
// seconds for the Console to take it, then removes the record, and hands the
// signal on to the handler that was there before it (faulthandler's, or the
// default), which ends the process. A record the Console didn't take stays
// in the spool for the next start.
//
// The handler allocates nothing and takes no lock: static buffers and
// system calls only. Linux only; elsewhere these do nothing.
#pragma once

#include <functional>
#include <string>

#include "core/crash.h"

namespace nsolid::py {

// With the GIL, after InitSampler(). Installs the handlers once per process:
// they stay across agent restarts and fork(). Returns the spool directory,
// or empty without one.
std::string InstallCrashHandlers();

// The agent the records name: set at every start, and after fork(). Empty
// once the agent stops: the handlers then only pass the signal on.
void SetCrashAgent(const std::string& agent_id);

// A thread of its own that waits for a crash and calls send with it; send
// returns whether the Console took the exit event. Stopped before fork()
// and at shutdown, like the agent's other threads.
void StartCrashWatcher(std::function<bool(const CrashRecord&)> send);
void StopCrashWatcher();
// In the child of a fork() that didn't stop the watcher first, which has no
// watcher thread: records are off until the next start. Async-signal-safe.
void ForgetCrashWatcherAfterFork();

}  // namespace nsolid::py
