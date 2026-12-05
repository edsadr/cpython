# gRPC, protobuf and abseil from source, at the versions N|Solid pins
# (deps/grpc and deps/protobuf in nodesource/nsolid). Used by deps.cmake
# (NSOLID_DEPS=bundled) and by deps/CMakeLists.txt, which installs them into
# a prefix for NSOLID_DEPS=prefix.
#
# Built static, position-independent and with hidden visibility: linked into
# _nsolid, nothing of theirs is exported, so the extension never clashes with
# the grpcio or protobuf wheels in the same process.

set(NSOLID_GRPC_VERSION "1.84.0")
set(NSOLID_PROTOBUF_VERSION "36.2")

# nsolid_fetch_deps(AGENT): only what _nsolid links gets built.
# nsolid_fetch_deps(INSTALL): everything gRPC installs, for a prefix.
macro(nsolid_fetch_deps mode)
  include(FetchContent)
  set(FETCHCONTENT_QUIET ON)

  # protobuf at N|Solid's version, in place of the one gRPC's submodule pins.
  # Its sources only: gRPC adds it to the build (PROTOBUF_ROOT_DIR).
  FetchContent_Declare(nsolid_protobuf
    GIT_REPOSITORY https://github.com/protocolbuffers/protobuf.git
    GIT_TAG v${NSOLID_PROTOBUF_VERSION}
    GIT_SHALLOW TRUE
    GIT_SUBMODULES ""
    SOURCE_SUBDIR not-added-here)

  if("${mode}" STREQUAL "AGENT")
    set(_nsolid_exclude EXCLUDE_FROM_ALL)
    set(_nsolid_install OFF)
  elseif("${mode}" STREQUAL "INSTALL")
    set(_nsolid_exclude)
    set(_nsolid_install ON)
  else()
    message(FATAL_ERROR "nsolid_fetch_deps: AGENT or INSTALL, not ${mode}")
  endif()

  FetchContent_Declare(nsolid_grpc
    GIT_REPOSITORY https://github.com/grpc/grpc.git
    GIT_TAG v${NSOLID_GRPC_VERSION}
    GIT_SHALLOW TRUE
    # grpc-proto has the channelz, health and reflection protos grpc++ builds.
    GIT_SUBMODULES
      third_party/abseil-cpp
      third_party/boringssl-with-bazel
      third_party/cares/cares
      third_party/grpc-proto
      third_party/re2
      third_party/zlib
    ${_nsolid_exclude})

  set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
  set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
  set(CMAKE_POSITION_INDEPENDENT_CODE ON)
  set(ABSL_PROPAGATE_CXX_STD ON CACHE BOOL "" FORCE)
  set(ABSL_ENABLE_INSTALL ${_nsolid_install} CACHE BOOL "" FORCE)
  set(protobuf_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(protobuf_INSTALL ${_nsolid_install} CACHE BOOL "" FORCE)
  set(protobuf_BUILD_PROTOC_BINARIES ON CACHE BOOL "" FORCE)
  set(protobuf_WITH_ZLIB OFF CACHE BOOL "" FORCE)
  set(utf8_range_ENABLE_INSTALL ${_nsolid_install} CACHE BOOL "" FORCE)
  set(gRPC_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(gRPC_INSTALL ${_nsolid_install} CACHE BOOL "" FORCE)
  set(gRPC_BUILD_CODEGEN ON CACHE BOOL "" FORCE)
  set(gRPC_BUILD_CSHARP_EXT OFF CACHE BOOL "" FORCE)
  foreach(lang CSHARP NODE OBJECTIVE_C PHP PYTHON RUBY)
    set(gRPC_BUILD_GRPC_${lang}_PLUGIN OFF CACHE BOOL "" FORCE)
  endforeach()
  # zlib's example programs link its shared library, which exports nothing
  # with hidden visibility.
  set(ZLIB_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
  # re2 builds its test library unless told not to, and it doesn't compile
  # with musl (int32_t undeclared in util/pcre.h).
  set(RE2_BUILD_TESTING OFF CACHE BOOL "" FORCE)
  set(gRPC_PROTOBUF_PROVIDER "module" CACHE STRING "" FORCE)
  set(gRPC_SSL_PROVIDER "module" CACHE STRING "" FORCE)
  set(gRPC_ZLIB_PROVIDER "module" CACHE STRING "" FORCE)
  set(gRPC_CARES_PROVIDER "module" CACHE STRING "" FORCE)
  set(gRPC_RE2_PROVIDER "module" CACHE STRING "" FORCE)
  set(gRPC_ABSL_PROVIDER "module" CACHE STRING "" FORCE)
  # Never link the build machine's libsystemd: a wheel can't count on it.
  set(gRPC_USE_SYSTEMD "OFF" CACHE STRING "" FORCE)
  # gRPC names its threads only with glibc, though musl has
  # pthread_setname_np too. The agent finds gRPC's threads by name to wait
  # for them to end before fork() (core/process.cc), so name them with musl.
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    include(CheckSymbolExists)
    check_symbol_exists(__GLIBC__ "features.h" NSOLID_HAVE_GLIBC)
    if(NOT NSOLID_HAVE_GLIBC)
      add_compile_definitions(GPR_LINUX_PTHREAD_NAME=1)
    endif()
  endif()
  # Everything they define stays inside _nsolid.
  set(CMAKE_CXX_VISIBILITY_PRESET hidden)
  set(CMAKE_C_VISIBILITY_PRESET hidden)
  set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)

  FetchContent_MakeAvailable(nsolid_protobuf)
  set(PROTOBUF_ROOT_DIR ${nsolid_protobuf_SOURCE_DIR} CACHE PATH "" FORCE)
  FetchContent_MakeAvailable(nsolid_grpc)

  if(_nsolid_install)
    # BoringSSL builds its tests with everything else; nothing installs them.
    get_property(_nsolid_ssl_targets
      DIRECTORY ${nsolid_grpc_SOURCE_DIR}/third_party/boringssl-with-bazel
      PROPERTY BUILDSYSTEM_TARGETS)
    foreach(t IN LISTS _nsolid_ssl_targets)
      if(t MATCHES "test|gtest|bench")
        set_target_properties(${t} PROPERTIES EXCLUDE_FROM_ALL ON)
      endif()
    endforeach()
  endif()
endmacro()
