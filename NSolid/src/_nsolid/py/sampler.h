// The StackSampler the CPU profiler reads Python's stacks with: unwind.c's
// frames, named by reading each code object's strings once per profile.
#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "core/profile.h"

namespace nsolid::py {

// With the GIL, once at start: checks that this interpreter can be
// unwound. False with the reason, which NewSampler() then repeats.
bool InitSampler(std::string* error);

// From any thread. skip_native_id is a thread left out of every sample:
// the agent's own worker, when it runs Python for the agent.
std::unique_ptr<StackSampler> NewSampler(uint64_t skip_native_id, std::string* error);

}  // namespace nsolid::py
