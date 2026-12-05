#include "core/log.h"

#include <unistd.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace nsolid {

namespace {

bool ReadDebugEnabled() {
  const char* v = getenv("NSOLID_DEBUG");
  return v != nullptr && *v != '\0' && strcmp(v, "0") != 0 && strcmp(v, "false") != 0;
}

// One write per line, so lines from several threads don't interleave.
void Emit(const char* prefix, const char* fmt, va_list ap) {
  char buf[2048];
  int n = snprintf(buf, sizeof(buf), "%s", prefix);
  if (n < 0) return;
  int m = vsnprintf(buf + n, sizeof(buf) - n - 1, fmt, ap);
  if (m < 0) return;
  size_t len = strnlen(buf, sizeof(buf) - 2);
  if (len == 0 || buf[len - 1] != '\n') buf[len++] = '\n';
  ssize_t ignored = write(STDERR_FILENO, buf, len);
  (void)ignored;
}

}  // namespace

bool DebugEnabled() {
  static const bool enabled = ReadDebugEnabled();
  return enabled;
}

void Debug(const char* fmt, ...) {
  if (!DebugEnabled()) return;
  char prefix[64];
  snprintf(prefix, sizeof(prefix), "NSOLID %d: ", static_cast<int>(getpid()));
  va_list ap;
  va_start(ap, fmt);
  Emit(prefix, fmt, ap);
  va_end(ap);
}

void Warn(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  Emit("N|Solid warning: ", fmt, ap);
  va_end(ap);
}

}  // namespace nsolid
