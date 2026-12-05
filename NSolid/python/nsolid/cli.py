"""nsolid-run: runs a command with the agent started, for interpreters where
the package's start-up file doesn't run (python -S, an embedding
application, a frozen tool), or to set the configuration on the command line.

    nsolid-run [--grpc HOST:PORT] [--app NAME] [--tags a,b] [--] python app.py
    nsolid-run app.py          # the same as: nsolid-run python app.py
"""

from __future__ import annotations

import argparse
import os
import sys
from pathlib import Path

RUN_DIR = Path(__file__).resolve().parent / "_run"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="nsolid-run", description=__doc__.split("\n\n")[0])
    parser.add_argument("--grpc", help="the Console's gRPC endpoint (NSOLID_GRPC)")
    parser.add_argument("--saas", help="an ingest token (NSOLID_SAAS)")
    parser.add_argument("--app", help="the application's name (NSOLID_APPNAME)")
    parser.add_argument("--tags", help="comma-separated tags (NSOLID_TAGS)")
    parser.add_argument("--insecure", action="store_true", help="plaintext (NSOLID_GRPC_INSECURE)")
    parser.add_argument("command", nargs=argparse.REMAINDER, help="the command to run")
    args = parser.parse_args(argv)
    command = [c for c in args.command if c != "--"] if args.command[:1] == ["--"] else args.command
    if not command:
        parser.error("no command to run")
    if command[0].endswith(".py"):
        command = [sys.executable, *command]

    env = dict(os.environ)
    for flag, name in (("grpc", "NSOLID_GRPC"), ("saas", "NSOLID_SAAS"),
                       ("app", "NSOLID_APPNAME"), ("tags", "NSOLID_TAGS")):
        if getattr(args, flag):
            env[name] = getattr(args, flag)
    if args.insecure:
        env["NSOLID_GRPC_INSECURE"] = "1"
    if not (env.get("NSOLID_GRPC") or env.get("NSOLID_SAAS")):
        parser.error("say where the Console is: --grpc, --saas, NSOLID_GRPC or NSOLID_SAAS")
    # _run/sitecustomize.py starts the agent, then runs the next sitecustomize.
    env["PYTHONPATH"] = os.pathsep.join(p for p in (str(RUN_DIR), env.get("PYTHONPATH")) if p)
    env["NSOLID_RUN"] = "1"
    try:
        os.execvpe(command[0], command, env)
    except OSError as e:
        print(f"nsolid-run: {command[0]}: {e.strerror}", file=sys.stderr)
        return 127
    return 0  # not reached


if __name__ == "__main__":
    raise SystemExit(main())
