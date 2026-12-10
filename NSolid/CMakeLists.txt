cmake_minimum_required(VERSION 3.28)
project(nsolid_agent LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

find_package(Python 3.12 REQUIRED COMPONENTS Interpreter Development.Module)

include(cmake/deps.cmake)

# --- Generated protocol code -------------------------------------------------
# proto/ is the N|Solid Console's packages/proto/proto, copied unchanged.

set(NSOLID_PROTO_DIR ${CMAKE_CURRENT_SOURCE_DIR}/proto)
set(NSOLID_GEN_DIR ${CMAKE_CURRENT_BINARY_DIR}/gen)
file(MAKE_DIRECTORY ${NSOLID_GEN_DIR})

set(NSOLID_MESSAGE_PROTOS
  asset.proto blocked_loop.proto command.proto common.proto exit.proto
  info.proto metrics.proto packages.proto profile.proto reconfigure.proto
  source_code.proto startup_times.proto
  opentelemetry/proto/common/v1/common.proto
  opentelemetry/proto/resource/v1/resource.proto
  opentelemetry/proto/metrics/v1/metrics.proto
  opentelemetry/proto/trace/v1/trace.proto
  opentelemetry/proto/logs/v1/logs.proto
  opentelemetry/proto/profiles/v1development/profiles.proto)
set(NSOLID_SERVICE_PROTOS
  nsolid_service.proto
  opentelemetry/proto/collector/metrics/v1/metrics_service.proto
  opentelemetry/proto/collector/trace/v1/trace_service.proto
  opentelemetry/proto/collector/logs/v1/logs_service.proto
  opentelemetry/proto/collector/profiles/v1development/profiles_service.proto)

set(NSOLID_PROTO_INCLUDES -I ${NSOLID_PROTO_DIR})
if(NSOLID_PROTO_INCLUDE)
  list(APPEND NSOLID_PROTO_INCLUDES -I ${NSOLID_PROTO_INCLUDE})
endif()

set(NSOLID_GEN_SOURCES)
foreach(proto IN LISTS NSOLID_MESSAGE_PROTOS NSOLID_SERVICE_PROTOS)
  string(REGEX REPLACE "\\.proto$" "" base ${proto})
  set(outs ${NSOLID_GEN_DIR}/${base}.pb.cc ${NSOLID_GEN_DIR}/${base}.pb.h)
  set(args --cpp_out=${NSOLID_GEN_DIR})
  if(proto IN_LIST NSOLID_SERVICE_PROTOS)
    list(APPEND outs ${NSOLID_GEN_DIR}/${base}.grpc.pb.cc ${NSOLID_GEN_DIR}/${base}.grpc.pb.h)
    list(APPEND args --grpc_out=${NSOLID_GEN_DIR} --plugin=protoc-gen-grpc=${NSOLID_GRPC_PLUGIN})
  endif()
  add_custom_command(
    OUTPUT ${outs}
    COMMAND ${NSOLID_PROTOC} ${NSOLID_PROTO_INCLUDES} ${args} ${NSOLID_PROTO_DIR}/${proto}
    DEPENDS ${NSOLID_PROTO_DIR}/${proto} ${NSOLID_CODEGEN_DEPENDS}
    COMMENT "protoc ${proto}"
    VERBATIM)
  list(FILTER outs INCLUDE REGEX "\\.cc$")
  list(APPEND NSOLID_GEN_SOURCES ${outs})
endforeach()

add_library(nsolid_proto STATIC ${NSOLID_GEN_SOURCES})
target_include_directories(nsolid_proto PUBLIC ${NSOLID_GEN_DIR})
target_link_libraries(nsolid_proto PUBLIC nsolid_deps)
set_target_properties(nsolid_proto PROPERTIES
  CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)

# --- The native core -----------------------------------------------------------
# It never includes Python.h: everything that touches the interpreter is in
# src/_nsolid/py and module.cc.

add_library(nsolid_core STATIC
  src/_nsolid/core/agent.cc
  src/_nsolid/core/channel.cc
  src/_nsolid/core/config.cc
  src/_nsolid/core/continuous.cc
  src/_nsolid/core/crash.cc
  src/_nsolid/core/log.cc
  src/_nsolid/core/otlp.cc
  src/_nsolid/core/process.cc
  src/_nsolid/core/profile.cc)
target_include_directories(nsolid_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src/_nsolid)
target_link_libraries(nsolid_core PUBLIC nsolid_proto)
# scikit-build-core passes the version from pyproject.toml; a plain CMake
# build, such as the one NodeSource's CPython bundles, reads it there.
if(NOT SKBUILD_PROJECT_VERSION_FULL)
  file(STRINGS ${CMAKE_CURRENT_SOURCE_DIR}/pyproject.toml NSOLID_VERSION_LINE REGEX "^version = \"[^\"]+\"$" LIMIT_COUNT 1)
  string(REGEX REPLACE "^version = \"([^\"]+)\"$" "\\1" SKBUILD_PROJECT_VERSION_FULL
    "${NSOLID_VERSION_LINE}")
endif()
if(NOT SKBUILD_PROJECT_VERSION_FULL)
  set(SKBUILD_PROJECT_VERSION_FULL "0.0.0+dev")
endif()
target_compile_definitions(nsolid_core PUBLIC
  NSOLID_AGENT_VERSION="${SKBUILD_PROJECT_VERSION_FULL}")
set_target_properties(nsolid_core PROPERTIES
  CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)

# --- The extension module ------------------------------------------------------

python_add_library(_nsolid MODULE WITH_SOABI
  src/_nsolid/module.cc
  src/_nsolid/py/attach.cc
  src/_nsolid/py/attrs.c
  src/_nsolid/py/crash.cc
  src/_nsolid/py/gc.cc
  src/_nsolid/py/heap.cc
  src/_nsolid/py/heapsample.cc
  src/_nsolid/py/hooks.cc
  src/_nsolid/py/loop.cc
  src/_nsolid/py/otel.cc
  src/_nsolid/py/sampler.cc
  src/_nsolid/py/selfread.c
  src/_nsolid/py/snapshot.cc
  src/_nsolid/py/unwind.c
  src/_nsolid/py/worker.cc)
target_link_libraries(_nsolid PRIVATE nsolid_core)
set_target_properties(_nsolid PROPERTIES C_STANDARD 11 C_VISIBILITY_PRESET hidden)
set_target_properties(_nsolid PROPERTIES
  CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
target_compile_options(_nsolid PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)
target_compile_options(nsolid_core PRIVATE -Wall -Wextra -Wno-unused-parameter)

# The heap sampling hooks read thread-local state on every allocation. On
# x86-64 the default TLS model calls __tls_get_addr for each read; TLS
# descriptors make it a load. (They are the default on arm64.)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64" AND NOT APPLE AND NOT WIN32)
  include(CheckCXXCompilerFlag)
  check_cxx_compiler_flag(-mtls-dialect=gnu2 NSOLID_HAVE_TLSDESC)
  if(NSOLID_HAVE_TLSDESC)
    set_source_files_properties(src/_nsolid/py/heapsample.cc
      PROPERTIES COMPILE_OPTIONS -mtls-dialect=gnu2)
  endif()
endif()

# A sanitizer build, for the nightly CI: NSOLID_SANITIZER=thread or address.
# The system's protobuf and gRPC aren't built with ThreadSanitizer, and their
# headers lay classes out differently under it (protobuf's MapFieldBase gains
# two counters): seeing __SANITIZE_THREAD__, the agent's code would disagree
# with the libraries about them and corrupt maps. GCC lets the macro be
# hidden while the code is still instrumented; clang's __has_feature can't be.
# CPython's headers still have to know, for their inline code's atomic reads
# (an object's owning thread, in Py_DECREF): _Py_THREAD_SANITIZER tells them.
set(NSOLID_SANITIZER "" CACHE STRING "Build the agent with a sanitizer: thread or address")
if(NSOLID_SANITIZER)
  foreach(t IN ITEMS _nsolid nsolid_core nsolid_proto)
    target_compile_options(${t} PRIVATE -fsanitize=${NSOLID_SANITIZER} -fno-omit-frame-pointer)
    if(NSOLID_SANITIZER STREQUAL "thread")
      target_compile_options(${t} PRIVATE -U__SANITIZE_THREAD__ -D_Py_THREAD_SANITIZER)
    endif()
  endforeach()
  target_link_options(_nsolid PRIVATE -fsanitize=${NSOLID_SANITIZER})
endif()

# Only PyInit__nsolid leaves the extension.
if(APPLE)
  target_link_options(_nsolid PRIVATE "LINKER:-exported_symbol,_PyInit__nsolid")
else()
  target_link_options(_nsolid PRIVATE
    "LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/src/_nsolid/exports.map"
    "LINKER:--exclude-libs,ALL")
endif()

# NodeSource's CPython links its own _nsolid, as a module of the interpreter
# (Tools/nsolid/build.py there): from these objects, and the libraries that
# CMake's file API lists for _nsolid.
file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/nsolid-objects.txt
  CONTENT "$<JOIN:$<TARGET_OBJECTS:_nsolid>,\n>\n")

install(TARGETS _nsolid LIBRARY DESTINATION .)
# Zero-code start: exactly one of these runs (python/nsolid.start says why).
install(FILES python/nsolid.pth python/nsolid.start DESTINATION .)
