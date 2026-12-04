# NodeSource CPython

This is CPython 3.15 with a small set of changes by NodeSource for N|Solid:
hooks that let the N|Solid agent observe the interpreter from start-up to
exit. Without `-X nsolid` or an `NSOLID_*` environment variable, the hooks do
nothing, and the interpreter behaves as upstream's.

As the Python Software Foundation License asks of a work based on Python,
this file summarizes the changes made to it.

## Branches

- `nsolid/3.15`: upstream's `v3.15.x` tag with NodeSource's changes on top.
  It starts at `v3.15.2`. At each new 3.15 release, the changes are rebased
  onto the new tag.
- `python/*`: work stacked on `nsolid/3.15`, one branch per layer, merged by
  pull request.

Upstream's `main` and `3.*` branches, and their workflows, are left as they
are.

## Changes from upstream

- `.github/workflows/nsolid.yml`: CI for the branches above. It builds a debug
  interpreter on Linux x86_64 and aarch64, with glibc and with musl, and runs
  the tests the hooks touch. It checks that the public ABI still matches
  `Doc/data/python3.15.abi` and that generated files are up to date.
- `NSOLID.md`: this file.

## Building and testing

As upstream's:

```sh
./configure --with-pydebug
make -j"$(nproc)"
make test TESTOPTS="test_embed test_capi test_sys"
```

`NSOLID_TESTS` in `.github/workflows/nsolid.yml` lists the tests CI runs.
