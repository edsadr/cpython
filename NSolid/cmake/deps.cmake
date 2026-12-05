# The agent's C++ dependencies: gRPC, protobuf and abseil.
#
# NSOLID_DEPS=bundled (the default) builds them from source at the versions
# N|Solid pins (deps-source.cmake), as part of this build.
#
# NSOLID_DEPS=prefix takes the same build, installed once by deps/ into
# NSOLID_DEPS_PREFIX. Wheels use it, so the dependencies are built once per
# platform instead of once per Python version:
#   cmake -S deps -B build/deps -DCMAKE_INSTALL_PREFIX=/opt/nsolid-deps
#   cmake --build build/deps && cmake --install build/deps
#   NSOLID_DEPS=prefix NSOLID_DEPS_PREFIX=/opt/nsolid-deps pip wheel .
#
# NSOLID_DEPS=system uses the gRPC and protobuf installed on the machine
# (apt install libgrpc++-dev protobuf-compiler-grpc), for development only.
#
# Each way this file defines:
#   nsolid_deps         an interface target to link against
#   NSOLID_PROTOC       the protoc executable or target
#   NSOLID_GRPC_PLUGIN  the grpc_cpp_plugin executable or target
#   NSOLID_PROTO_INCLUDE  where google/protobuf/*.proto are, or empty

set(NSOLID_DEPS "bundled" CACHE STRING "Where gRPC and protobuf come from: bundled, prefix or system")
set_property(CACHE NSOLID_DEPS PROPERTY STRINGS bundled prefix system)
set(NSOLID_DEPS_PREFIX "" CACHE PATH "With NSOLID_DEPS=prefix: where deps/ installed them")

include(${CMAKE_CURRENT_LIST_DIR}/deps-source.cmake)

add_library(nsolid_deps INTERFACE)
set(NSOLID_PROTO_INCLUDE "")

if(NSOLID_DEPS STREQUAL "system")
  find_package(Protobuf REQUIRED)
  find_package(gRPC CONFIG REQUIRED)
  find_program(NSOLID_GRPC_PLUGIN_PATH grpc_cpp_plugin REQUIRED)
  target_link_libraries(nsolid_deps INTERFACE gRPC::grpc++ protobuf::libprotobuf)
  set(NSOLID_PROTOC ${Protobuf_PROTOC_EXECUTABLE})
  set(NSOLID_GRPC_PLUGIN ${NSOLID_GRPC_PLUGIN_PATH})
  message(STATUS "nsolid: system gRPC ${gRPC_VERSION}, protobuf ${Protobuf_VERSION} (development only)")
elseif(NSOLID_DEPS STREQUAL "prefix")
  if(NOT NSOLID_DEPS_PREFIX OR NOT IS_DIRECTORY "${NSOLID_DEPS_PREFIX}")
    message(FATAL_ERROR "NSOLID_DEPS=prefix needs NSOLID_DEPS_PREFIX: where deps/ installed them")
  endif()
  # Searched first, so the machine's own gRPC or protobuf never stands in.
  list(PREPEND CMAKE_PREFIX_PATH ${NSOLID_DEPS_PREFIX})
  find_package(absl CONFIG REQUIRED)
  find_package(protobuf CONFIG REQUIRED)
  find_package(gRPC CONFIG REQUIRED)
  if(NOT gRPC_VERSION VERSION_EQUAL NSOLID_GRPC_VERSION)
    message(FATAL_ERROR "${NSOLID_DEPS_PREFIX} has gRPC ${gRPC_VERSION}, not ${NSOLID_GRPC_VERSION}")
  endif()
  target_link_libraries(nsolid_deps INTERFACE gRPC::grpc++ protobuf::libprotobuf)
  set(NSOLID_PROTOC $<TARGET_FILE:protobuf::protoc>)
  set(NSOLID_GRPC_PLUGIN $<TARGET_FILE:gRPC::grpc_cpp_plugin>)
  set(NSOLID_PROTO_INCLUDE ${NSOLID_DEPS_PREFIX}/include)
  message(STATUS "nsolid: gRPC ${gRPC_VERSION}, protobuf ${protobuf_VERSION} from ${NSOLID_DEPS_PREFIX}")
elseif(NSOLID_DEPS STREQUAL "bundled")
  nsolid_fetch_deps(AGENT)
  target_link_libraries(nsolid_deps INTERFACE grpc++ libprotobuf)
  set(NSOLID_PROTOC $<TARGET_FILE:protoc>)
  set(NSOLID_GRPC_PLUGIN $<TARGET_FILE:grpc_cpp_plugin>)
  set(NSOLID_CODEGEN_DEPENDS protoc grpc_cpp_plugin)
  set(NSOLID_PROTO_INCLUDE ${nsolid_protobuf_SOURCE_DIR}/src)
  message(STATUS "nsolid: bundled gRPC ${NSOLID_GRPC_VERSION}, protobuf ${NSOLID_PROTOBUF_VERSION}")
else()
  message(FATAL_ERROR "NSOLID_DEPS must be bundled, prefix or system, not ${NSOLID_DEPS}")
endif()
