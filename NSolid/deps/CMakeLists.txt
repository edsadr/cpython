# gRPC, protobuf and abseil, built as the agent's bundled build builds them
# and installed into CMAKE_INSTALL_PREFIX, for NSOLID_DEPS=prefix
# (cmake/deps.cmake). Wheel builds run it once per platform.
cmake_minimum_required(VERSION 3.28)
project(nsolid_deps LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

include(${CMAKE_CURRENT_SOURCE_DIR}/../cmake/deps-source.cmake)
nsolid_fetch_deps(INSTALL)
