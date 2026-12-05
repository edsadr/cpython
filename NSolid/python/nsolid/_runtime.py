"""What the interpreter is, for the agent's info."""

from __future__ import annotations

import os
import sys


def version() -> str:
    v = sys.version_info
    out = f"{v.major}.{v.minor}.{v.micro}"
    if v.releaselevel != "final":
        out += {"alpha": "a", "beta": "b", "candidate": "rc"}[v.releaselevel] + str(v.serial)
    return out


def flags(hooks_present: bool) -> list[str]:
    import sysconfig

    out = []
    if sysconfig.get_config_var("Py_GIL_DISABLED"):
        out.append("free-threaded")
    jit = getattr(sys, "_jit", None)
    if jit is not None and getattr(jit, "is_enabled", lambda: False)():
        out.append("jit")
    if hasattr(sys, "gettotalrefcount"):
        out.append("debug")
    if hooks_present:
        out.append("nodesource")
    return out


def main() -> str:
    """The application's entry point: a script's path, or -m and its module."""
    argv = getattr(sys, "orig_argv", None) or []
    args = argv[1:]
    for i, a in enumerate(args):
        if a == "-m" and i + 1 < len(args):
            return f"-m {args[i + 1]}"
        if a.startswith("-m") and len(a) > 2:
            return f"-m {a[2:]}"
        if a == "-c":
            return "-c"
        if not a.startswith("-"):
            return os.path.abspath(a)
    if sys.argv and sys.argv[0] and sys.argv[0] not in ("-c", "-m"):
        return os.path.abspath(sys.argv[0])
    return ""


def app_name() -> str:
    """A name for an application that names none: its script or module."""
    m = main()
    if m.startswith("-m "):
        return m[3:].split(".")[0]
    if m and m != "-c":
        return os.path.splitext(os.path.basename(m))[0]
    return ""


def info() -> dict:
    import _nsolid

    hooks = _nsolid.hooks()
    v = version()
    return {
        "name": sys.implementation.name,
        "version": v,
        "flags": flags(hooks["present"]),
        "description": sys.version,
        "exec_path": sys.executable,
        "main": main(),
        "versions": {"python": v},
    }
