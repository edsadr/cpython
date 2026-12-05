// The agent's own messages, on stderr. Warnings always; debug lines only
// with NSOLID_DEBUG set, as N|Solid's agent does with NODE_DEBUG_NATIVE.
#pragma once

namespace nsolid {

bool DebugEnabled();
void Debug(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void Warn(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

}  // namespace nsolid
