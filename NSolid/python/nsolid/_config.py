"""The agent's starting configuration, read as N|Solid for Node.js reads it.

Precedence: the arguments to nsolid.start(), then NSOLID_* variables, then
pyproject.toml's [tool.nsolid] table (and its [project] name and version),
then the defaults. Keys are N|Solid's (app, appVersion, tags, interval...).
"""

from __future__ import annotations

import os
import sys

# pathlib and typing cost 15 ms to import, and this runs at every start.
TYPE_CHECKING = False
if TYPE_CHECKING:
    from typing import Any

# The variables that say where the Console is; any of them turns the agent on.
ENABLING = ("NSOLID_GRPC", "NSOLID_SAAS")
# N|Solid also reads these, for agents Python doesn't have.
UNSUPPORTED = ("NSOLID_COMMAND", "NSOLID_OTLP", "NSOLID_STATSD")

_STRINGS = {
    "NSOLID_GRPC": "grpc",
    "NSOLID_SAAS": "saas",
    "NSOLID_GRPC_CERTS": "grpcCerts",
    "NSOLID_GRPC_CLIENT_CERT": "grpcClientCert",
    "NSOLID_GRPC_CLIENT_KEY": "grpcClientKey",
    "NSOLID_GRPC_KEYLOG": "grpcKeylogFile",
    "NSOLID_HOSTNAME": "hostname",
    "NSOLID_ENV": "env",
    "NSOLID_LOG_LEVEL": "logLevel",
}
_BOOLS = {
    "NSOLID_GRPC_INSECURE": "grpcInsecure",
    "NSOLID_TRACING_ENABLED": "tracingEnabled",
    "NSOLID_ASSETS_ENABLED": "assetsEnabled",
    "NSOLID_REDACT_SNAPSHOTS": "redactSnapshots",
    "NSOLID_DISABLE_SNAPSHOTS": "disableSnapshots",
    "NSOLID_SOURCE_CODE_ENABLED": "sourceCodeEnabled",
    "NSOLID_PAUSE_METRICS": "pauseMetrics",
    "NSOLID_ASYNCIO_TRACKING": "asyncioTracking",
    "NSOLID_CONT_CPU_PROFILE": "contCpuProfile",
}
_INTS = {
    "NSOLID_INTERVAL": "interval",
    "NSOLID_BLOCKED_LOOP_THRESHOLD": "blockedLoopThreshold",
    "NSOLID_GIL_HOLD_THRESHOLD": "gilHoldThreshold",
    "NSOLID_CONT_CPU_PROFILE_INTERVAL": "contCpuProfileInterval",
}


def enabled(environ: os._Environ[str] | dict[str, str] | None = None) -> bool:
    """Whether the environment asks for the agent. -E and -I ignore it."""
    if sys.flags.ignore_environment:
        return False
    env = os.environ if environ is None else environ
    return any(env.get(name) for name in ENABLING)


def _bool(value: str) -> bool | None:
    v = value.strip().lower()
    if v in ("1", "true", "yes", "on"):
        return True
    if v in ("0", "false", "no", "off"):
        return False
    return None


def _tags(value: Any) -> list[str]:
    if isinstance(value, str):
        return [t.strip() for t in value.split(",") if t.strip()]
    if isinstance(value, (list, tuple)):
        return [str(t).strip() for t in value if str(t).strip()]
    return []


def from_environment(environ: dict[str, str] | os._Environ[str] | None = None) -> dict[str, Any]:
    env = os.environ if environ is None else environ
    out: dict[str, Any] = {}
    for name, key in _STRINGS.items():
        if env.get(name):
            out[key] = env[name]
    for name, key in _BOOLS.items():
        if name in env and (b := _bool(env[name])) is not None:
            out[key] = b
    for name, key in _INTS.items():
        try:
            n = int(env.get(name, ""))
        except ValueError:
            continue
        if n > 0:
            out[key] = n
    app = env.get("NSOLID_APPNAME") or env.get("NSOLID_APP")
    if app:
        out["app"] = app
    if env.get("NSOLID_TAGS"):
        out["tags"] = _tags(env["NSOLID_TAGS"])
    if env.get("NSOLID_TRACE_SAMPLE_RATE"):
        try:
            rate = float(env["NSOLID_TRACE_SAMPLE_RATE"])
            if 0 <= rate <= 1:
                out["traceSampleRate"] = rate
        except ValueError:
            pass
    return out


def find_pyproject(start: str) -> str | None:
    d = start
    while True:
        p = os.path.join(d, "pyproject.toml")
        if os.path.isfile(p):
            return p
        parent = os.path.dirname(d)
        if parent == d:
            return None
        d = parent


def from_pyproject(path: str | None) -> dict[str, Any]:
    """[tool.nsolid] as it is, plus app and appVersion from [project]."""
    if path is None:
        return {}
    try:
        import tomllib

        with open(path, "rb") as f:
            data = tomllib.load(f)
    except Exception:
        return {}
    out: dict[str, Any] = {}
    project = data.get("project") or {}
    if isinstance(project.get("name"), str):
        out["app"] = project["name"]
    if isinstance(project.get("version"), str):
        out["appVersion"] = project["version"]
    tool = (data.get("tool") or {}).get("nsolid") or {}
    if isinstance(tool, dict):
        for k, v in tool.items():
            out[k] = _tags(v) if k == "tags" else v
    return out


def main_dir() -> str:
    """Where the application's main script is; the working directory without one."""
    main = sys.modules.get("__main__")
    f = getattr(main, "__file__", None)
    if f:
        return os.path.dirname(os.path.realpath(f))
    if sys.argv and sys.argv[0] and os.path.exists(sys.argv[0]):
        return os.path.dirname(os.path.realpath(sys.argv[0]))
    return os.getcwd()


def build(overrides: dict[str, Any] | None = None) -> dict[str, Any]:
    config: dict[str, Any] = {}
    config.update(from_pyproject(find_pyproject(main_dir())))
    config.update(from_environment())
    if overrides:
        config.update({k: (_tags(v) if k == "tags" else v) for k, v in overrides.items()})
    if not config.get("app"):
        from ._runtime import app_name

        if name := app_name():
            config["app"] = name
    return config
