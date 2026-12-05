#!/usr/bin/env bash
# Builds gRPC, protobuf and abseil as the agent links them (deps/) and
# installs them into PREFIX, for NSOLID_DEPS=prefix. Wheel builds run it once
# per platform (cibuildwheel's before-all); then every Python version's
# wheel builds against PREFIX instead of building them again.
#
#   tools/build-deps.sh PREFIX
set -euo pipefail

prefix=${1:?usage: tools/build-deps.sh PREFIX}
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)

if [ -e "$prefix/.nsolid-deps" ]; then
  echo "build-deps: $prefix has them already: $(cat "$prefix/.nsolid-deps")"
  exit 0
fi

# CMake 3.28 or later; manylinux and musllinux images have pipx for it.
cmake_ok() {
  local v
  v=$(cmake --version 2>/dev/null | awk 'NR == 1 { print $3 }')
  [ -n "$v" ] && [ "$(printf '%s\n%s\n' 3.28 "$v" | sort -V | head -n 1)" = 3.28 ]
}
if ! cmake_ok; then
  pipx install --force cmake
  PATH="$(pipx environment --value PIPX_BIN_DIR):$PATH"
  export PATH
fi
if ! command -v ninja >/dev/null && command -v pipx >/dev/null; then
  pipx install --force ninja
  PATH="$(pipx environment --value PIPX_BIN_DIR):$PATH"
  export PATH
fi
generator=()
if command -v ninja >/dev/null; then generator=(-G Ninja); fi
jobs=$(getconf _NPROCESSORS_ONLN 2>/dev/null || sysctl -n hw.ncpu)

build=${NSOLID_DEPS_BUILD:-$(mktemp -d)}
echo "build-deps: building in $build with $jobs jobs, installing into $prefix"
cmake -S "$root/deps" -B "$build" "${generator[@]}" \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$prefix"
cmake --build "$build" --parallel "$jobs"
cmake --install "$build"
sed -nE 's/^set\(NSOLID_(GRPC|PROTOBUF)_VERSION "(.*)"\)$/\1=\2/p' \
  "$root/cmake/deps-source.cmake" > "$prefix/.nsolid-deps"
echo "build-deps: done: $(tr '\n' ' ' < "$prefix/.nsolid-deps")"
