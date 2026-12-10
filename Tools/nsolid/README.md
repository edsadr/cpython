# N|Solid's agent in this interpreter

`build.py` builds N|Solid's agent (`NSolid/`) into this interpreter.
`make install` then installs it with the standard library: the `_nsolid`
module in `lib-dynload`, and the `nsolid` package (`Lib/nsolid`, a link to
`NSolid/python/nsolid`). The interpreter starts it itself, before `site`,
when `-X nsolid` or an `NSOLID_*` variable asks for it (`NSOLID.md`).
Nothing imports it otherwise.

## Building

```sh
./configure
make -j"$(nproc)"
./python Tools/nsolid/build.py
make -j"$(nproc)"
make install
```

The script needs CMake 3.28 or later and a C++17 compiler. Its first run
builds gRPC, protobuf and abseil from source, at N|Solid's versions, into
`build/nsolid/deps`: about half an hour on 4 cores. `--deps PREFIX` puts them
elsewhere, to build them once for several trees. Later runs build only the
agent. `--system-deps` links the system's gRPC and protobuf instead
(Debian's `libgrpc++-dev` and `protobuf-compiler-grpc`), for development and
CI: the agent then needs those libraries to run. With `--enable-shared`,
`./python` finds the build's libpython only with
`LD_LIBRARY_PATH=$PWD`, for the script as for anything else.

What it does:

1. Runs `make inclinstall DESTDIR=build/nsolid/headers`, for the headers
   `make install` installs. CMake's FindPython wants `pyconfig.h` beside
   `Python.h`, as an installed interpreter has them, not as a build tree
   does.
2. Builds the agent with its own CMake (`NSolid/CMakeLists.txt`) in
   `build/nsolid/cmake`, against those headers, with the interpreter's
   compilers. It is the build a wheel of the agent gets.
3. Writes `Modules/Setup.local`: `_nsolid` as a `*shared*` module, linked
   from that build's objects and the libraries CMake's file API lists for
   it, and `-lstdc++`. `make` then links `Modules/_nsolid*.so` and checks
   that it imports, as for the other shared modules, and links it again
   when the agent's build changes.

To build the interpreter without the agent again, empty
`Modules/Setup.local` and run `make`.

## Why a shared module

Built in (`*static*`), the agent would put libstdc++, gRPC and protobuf in
`python` or `libpython`, where they could clash with an application's own
grpcio and protobuf. As a shared module, `_nsolid` has gRPC, protobuf and
abseil linked in, their symbols hidden (`--exclude-libs,ALL`), and is the
only part of the interpreter that needs libstdc++: `ldd python` and
`ldd libpython3.15.so` don't list it.

And no configure option: `configure` is generated, and every upstream
release would conflict with a change to it.

## Which agent runs

The bundled agent is in the standard library, which comes before
site-packages: with the `nsolid` wheel installed as well, the bundled agent
runs. `nsolid.__version__` says which version it is.

## Testing

`Lib/test/test_nsolid.py` tests the bundled agent when the build has it.
The agent's own suite runs against this interpreter, from another Python
with the suite's dependencies (`NSolid/README.md`):

```sh
NSOLID_TEST_PYTHON=$PWD/python python3 -m pytest NSolid/tests
```

## Releases

`.github/workflows/nsolid-release.yml` builds a release candidate for Linux
x86_64 with glibc, on request (or when it or this directory changes): CI's
gates first (`nsolid.yml`), then the interpreter with
`--enable-optimizations --with-lto --enable-shared`, gRPC and the agent
from source, `NSOLID_TESTS`, `make install` into a staging directory, a
check that only `_nsolid` links libstdc++, the agent's suite on the
installed interpreter, and stock CPython 3.15's sampling profiler printing
the stack of a process on it. The candidate is the run's artifact:
`nodesource-cpython-<version>-nsolid-<agent version>-linux-x86_64-gnu.tar.xz`
and its SHA-256, the interpreter installed in `/opt/nodesource/python3.15`.
It runs from any directory (`bin/python3.15` finds `lib/` beside it) on
glibc 2.35 or later. Nothing is published.
