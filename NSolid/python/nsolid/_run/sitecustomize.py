"""Put first on PYTHONPATH by nsolid-run: starts N|Solid's agent, then runs
the sitecustomize module that would have run without it, if there is one."""

import importlib.machinery
import importlib.util
import os
import sys


def _chain() -> None:
    here = os.path.dirname(os.path.abspath(__file__))
    for entry in sys.path:
        if os.path.abspath(entry or os.getcwd()) == here:
            continue
        spec = importlib.machinery.PathFinder.find_spec("sitecustomize", [entry])
        if spec is not None and spec.loader is not None:
            module = importlib.util.module_from_spec(spec)
            sys.modules["sitecustomize"] = module
            spec.loader.exec_module(module)
            return


try:
    import nsolid._bootstrap

    nsolid._bootstrap.maybe_start()
finally:
    _chain()
