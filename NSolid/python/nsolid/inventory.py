"""The installed distributions, as the agent's package inventory.

Each entry names a distribution by its PyPI name and version, where it is
installed, what it requires (Requires-Dist, without what only an extra
brings in), the names it is imported by
(PyYAML is imported as yaml), and whether one of those is loaded.
"""

from __future__ import annotations

import re
import sys
from collections import defaultdict
from importlib import metadata

_NAME = re.compile(r"^\s*([A-Za-z0-9][A-Za-z0-9._-]*)")
# A requirement only an extra brings in ("uvloop; extra == 'speed'") may not
# be installed: it isn't one of the distribution's dependencies.
_EXTRA = re.compile(r";.*\bextra\s*==")


def normalize(name: str) -> str:
    """PEP 503's normalized name."""
    return re.sub(r"[-_.]+", "-", name).lower()


def _requirement_name(requirement: str) -> str | None:
    if _EXTRA.search(requirement):
        return None
    m = _NAME.match(requirement)
    return m.group(1) if m else None


def packages() -> list[dict]:
    loaded = {name.partition(".")[0] for name in list(sys.modules)}
    imports_by_dist: dict[str, set[str]] = defaultdict(set)
    try:
        for module, dists in metadata.packages_distributions().items():
            for d in dists:
                imports_by_dist[normalize(d)].add(module)
    except Exception:  # noqa: BLE001
        pass

    out: list[dict] = []
    seen: set[tuple[str, str]] = set()
    for dist in metadata.distributions():
        try:
            name = dist.metadata["Name"]
            version = dist.version
        except Exception:  # noqa: BLE001
            continue
        if not name:
            continue
        path = str(getattr(dist, "_path", "") or dist.locate_file(""))
        key = (normalize(name), path)
        if key in seen:
            continue
        seen.add(key)
        modules = sorted(imports_by_dist.get(normalize(name), ()))
        requires = []
        for r in dist.requires or []:
            n = _requirement_name(r)
            if n and n not in requires:
                requires.append(n)
        own = name.replace("-", "_").lower()
        out.append(
            {
                "path": path,
                "name": name,
                "version": version or "",
                "main": "",
                "dependencies": [],
                "required": any(m in loaded for m in modules),
                "ecosystem": "pypi",
                "dependencyNames": requires,
                "modules": [m for m in modules if m.lower() != own],
            }
        )
    out.sort(key=lambda p: (normalize(p["name"]), p["path"]))
    return out
