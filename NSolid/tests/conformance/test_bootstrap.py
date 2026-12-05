"""Starting with zero code changes, and staying inert without NSOLID_*."""

import os
import subprocess

import pytest
from conftest import PYTHON

INSTALLED = not os.environ.get("NSOLID_TEST_PYTHONPATH")


def without_site_path() -> str:
    """Where the agent is for a python -S: the build tree, or the installed
    wheel's site-packages, which -S leaves off sys.path."""
    if extra := os.environ.get("NSOLID_TEST_PYTHONPATH"):
        return extra
    return subprocess.check_output(
        [PYTHON, "-c", "import sysconfig; print(sysconfig.get_paths()['platlib'])"],
        text=True).strip()


def run(code: str, env: dict[str, str], *args: str) -> subprocess.CompletedProcess:
    full = {k: v for k, v in os.environ.items() if not k.startswith("NSOLID_")}
    if extra := os.environ.get("NSOLID_TEST_PYTHONPATH"):
        full["PYTHONPATH"] = extra
    full.update(env)
    return subprocess.run([PYTHON, *args, "-c", code], env=full, capture_output=True,
                          text=True, timeout=30)


def test_inert_without_the_environment():
    r = run("import _nsolid, nsolid; print(_nsolid.agent_id(), nsolid.status())", {})
    assert r.stdout.strip() == "None None", r.stderr
    assert r.stderr == ""


@pytest.mark.skipif(not INSTALLED, reason="needs the installed wheel's start-up file")
def test_starts_exactly_once(console):
    r = run("import _nsolid, nsolid._bootstrap as b; print(_nsolid.agent_id() == b._STARTED)",
            console.env())
    assert r.stdout.strip() == "True", r.stderr
    assert len(console.sessions) == 1


@pytest.mark.skipif(not INSTALLED, reason="needs the installed wheel's start-up file")
@pytest.mark.parametrize("flag", ["-E", "-I"])
def test_ignore_environment_turns_it_off(console, flag):
    r = run("import _nsolid; print(_nsolid.agent_id())", console.env(), flag)
    assert r.stdout.strip() == "None", r.stderr


def test_nsolid_run_chains_the_users_sitecustomize(console, tmp_path):
    # nsolid-run's own process imports it too: only the command it runs prints.
    (tmp_path / "sitecustomize.py").write_text(
        "import os\nif os.environ.get('NSOLID_RUN'): print('user sitecustomize', flush=True)\n")
    env = {k: v for k, v in os.environ.items() if not k.startswith("NSOLID_")}
    paths = [str(tmp_path), os.environ.get("NSOLID_TEST_PYTHONPATH", "")]
    env["PYTHONPATH"] = os.pathsep.join(p for p in paths if p)
    r = subprocess.run(
        [PYTHON, "-m", "nsolid.cli", "--grpc", console.address, "--insecure", "--app", "ran",
         "--", PYTHON, "-c", "import _nsolid; print(_nsolid.agent_id() is not None)"],
        env=env, capture_output=True, text=True, timeout=30)
    assert r.stdout.split() == ["user", "sitecustomize", "True"], r.stderr
    assert len(console.sessions) == 1


# Python 3.15 imports nsolid._bootstrap at every start, agent or not; a start
# with the agent imports the rest. Neither may pull in these modules, which
# cost from 5 ms (enum) to 40 ms (importlib.metadata) on their own.
HEAVY = ("importlib.metadata", "typing", "pathlib", "traceback", "enum", "logging")


def test_importing_the_bootstrap_is_cheap():
    code = ("import sys; before = set(sys.modules); import nsolid._bootstrap; "
            f"print(sorted(m for m in {HEAVY!r} if m in sys.modules and m not in before))")
    r = run(code, {"PYTHONPATH": without_site_path()}, "-S")
    assert r.stdout.strip() == "[]", r.stderr


def test_starting_the_agent_is_cheap(console, tmp_path):
    # From a directory without a pyproject.toml, which tomllib would read.
    code = ("import sys; before = set(sys.modules); import nsolid; nsolid.start(); "
            f"print(sorted(m for m in {HEAVY!r} if m in sys.modules and m not in before))")
    full = {k: v for k, v in console.env().items()}
    full["PYTHONPATH"] = without_site_path()
    r = subprocess.run([PYTHON, "-S", "-c", code], env=full, capture_output=True, text=True,
                       timeout=30, cwd=tmp_path)
    assert r.stdout.strip() == "[]", r.stderr
