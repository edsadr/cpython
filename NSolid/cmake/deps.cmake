# The agent's C++ dependencies: gRPC, protobuf and abseil.
#
# NSOLID_DEPS=bundled (the default, and what wheels use) builds them from
# source at the versions N|Solid pins, and links them statically into
# _nsolid. With hidden visibility and a version script, nothing of theirs is
# exported, so the extension never clashes with the grpcio or protobuf wheels
# in the same process.
#
# NSOLID_DEPS=system uses the gRPC and protobuf installed on the machine
# (apt install libgrpc++-dev protobuf-compiler-grpc), for development only.
#
# Either way this file defines:
#   nsolid_deps         an interface target to link against
#   NSOLID_PROTOC       the protoc executable or target
#   NSOLID_GRPC_PLUGIN  the grpc_cpp_plugin executable or target

set(NSOLID_DEPS "bundled" CACHE STRING "Where gRPC and protobuf come from: bundled or system")
set_property(CACHE NSOLID_DEPS PROPERTY STRINGS bundled system)

# N|Solid's versions (deps/grpc and deps/protobuf in nodesource/nsolid).
set(NSOLID_GRPC_VERSION "1.84.0")
set(NSOLID_PROTOBUF_VERSION "36.2")

add_library(nsolid_deps INTERFACE)

if(NSOLID_DEPS STREQUAL "system")
  find_package(Protobuf REQUIRED)
  find_package(gRPC CONFIG REQUIRED)
  find_program(NSOLID_GRPC_PLUGIN_PATH grpc_cpp_plugin REQUIRED)
  target_link_libraries(nsolid_deps INTERFACE gRPC::grpc++ protobuf::libprotobuf)
  set(NSOLID_PROTOC ${Protobuf_PROTOC_EXECUTABLE})
  set(NSOLID_GRPC_PLUGIN ${NSOLID_GRPC_PLUGIN_PATH})
  message(STATUS "nsolid: system gRPC ${gRPC_VERSION}, protobuf ${Protobuf_VERSION} (development only)")
elseif(NSOLID_DEPS STREQUAL "bundled")
  include(FetchContent)
  set(FETCHCONTENT_QUIET ON)

  # protobuf at N|Solid's version, in place of the one gRPC's submodule pins.
  FetchContent_Declare(nsolid_protobuf
    GIT_REPOSITORY https://github.com/protocolbuffers/protobuf.git
    GIT_TAG v${NSOLID_PROTOBUF_VERSION}
    GIT_SHALLOW TRUE
    GIT_SUBMODULES "")
  FetchContent_GetProperties(nsolid_protobuf)
  if(NOT nsolid_protobuf_POPULATED)
    FetchContent_Populate(nsolid_protobuf)
  endif()

  FetchContent_Declare(nsolid_grpc
    GIT_REPOSITORY https://github.com/grpc/grpc.git
    GIT_TAG v${NSOLID_GRPC_VERSION}
    GIT_SHALLOW TRUE
    GIT_SUBMODULES
      third_party/abseil-cpp
      third_party/boringssl-with-bazel
      third_party/cares/cares
      third_party/re2
      third_party/zlib)

  set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
  set(CMAKE_POSITION_INDEPENDENT_CODE ON)
  set(ABSL_PROPAGATE_CXX_STD ON CACHE BOOL "" FORCE)
  set(ABSL_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
  set(protobuf_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(protobuf_INSTALL OFF CACHE BOOL "" FORCE)
  set(protobuf_BUILD_PROTOC_BINARIES ON CACHE BOOL "" FORCE)
  set(protobuf_WITH_ZLIB OFF CACHE BOOL "" FORCE)
  set(utf8_range_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
  set(gRPC_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(gRPC_INSTALL OFF CACHE BOOL "" FORCE)
  set(gRPC_BUILD_CODEGEN ON CACHE BOOL "" FORCE)
  set(gRPC_BUILD_CSHARP_EXT OFF CACHE BOOL "" FORCE)
  foreach(lang CSHARP NODE OBJECTIVE_C PHP PYTHON RUBY)
    set(gRPC_BUILD_GRPC_${lang}_PLUGIN OFF CACHE BOOL "" FORCE)
  endforeach()
  set(gRPC_PROTOBUF_PROVIDER "module" CACHE STRING "" FORCE)
  set(PROTOBUF_ROOT_DIR ${nsolid_protobuf_SOURCE_DIR} CACHE PATH "" FORCE)
  set(gRPC_SSL_PROVIDER "module" CACHE STRING "" FORCE)
  set(gRPC_ZLIB_PROVIDER "module" CACHE STRING "" FORCE)
  set(gRPC_CARES_PROVIDER "module" CACHE STRING "" FORCE)
  set(gRPC_RE2_PROVIDER "module" CACHE STRING "" FORCE)
  set(gRPC_ABSL_PROVIDER "module" CACHE STRING "" FORCE)
  # Everything they define stays inside _nsolid.
  set(CMAKE_CXX_VISIBILITY_PRESET hidden)
  set(CMAKE_C_VISIBILITY_PRESET hidden)
  set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)

  FetchContent_MakeAvailable(nsolid_grpc)

  target_link_libraries(nsolid_deps INTERFACE grpc++ libprotobuf)
  set(NSOLID_PROTOC $<TARGET_FILE:protoc>)
  set(NSOLID_GRPC_PLUGIN $<TARGET_FILE:grpc_cpp_plugin>)
  set(NSOLID_CODEGEN_DEPENDS protoc grpc_cpp_plugin)
  message(STATUS "nsolid: bundled gRPC ${NSOLID_GRPC_VERSION}, protobuf ${NSOLID_PROTOBUF_VERSION}")
else()
  message(FATAL_ERROR "NSOLID_DEPS must be bundled or system, not ${NSOLID_DEPS}")
endif()
