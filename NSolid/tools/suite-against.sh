#!/usr/bin/env bash
# Build the agent against a Python, with the machine's gRPC
# (NSOLID_DEPS=system), and run the conformance suite in that Python. The
# nightly CI (.github/workflows/nsolid-nightly.yml) runs it against CPython's
# main branch, sanitizer builds and the latest release of each Python.
#
#   tools/suite-against.sh PYTHON BUILD_DIR [CMAKE_ARG...] [-- PYTEST_ARG...]
#
# pytest gets tests/ unless PYTEST_ARGs are given (paths relative to NSolid/).
#
# HARNESS is a Python with pytest, grpcio, grpcio-tools and protobuf, which
# runs pytest and the mock Console: grpcio has no wheels for free-threaded or
# unreleased Pythons. python3 when unset.
set -euo pipefail

py=$1
build=$2
shift 2
cmake_args=()
while [ $# -gt 0 ] && [ "$1" != "--" ]; do
  cmake_args+=("$1")
  shift
done
[ $# -gt 0 ] && shift
here=$(cd "$(dirname "$0")/.." && pwd)
harness=${HARNESS:-python3}

"$py" -VV
cmake -S "$here" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DPython_EXECUTABLE="$py" -DNSOLID_DEPS=system "${cmake_args[@]}"
cmake --build "$build"
# The OpenTelemetry bridge's tests import the SDK in the processes under
# test: pure Python, so the harness's pip installs it for any version.
"$harness" -m pip install -q --target "$build/otel" opentelemetry-sdk

cd "$here"
NSOLID_TEST_PYTHON="$py" \
NSOLID_TEST_PYTHONPATH="$build:$here/python:$build/otel" \
  "$harness" -m pytest -q -p no:cacheprovider "${@:-tests}"
