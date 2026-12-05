"""Mirrors N|Solid's test/agents/test-grpc-packages.mjs."""


def install(site, name, version, module, requires=()):
    """A distribution in site: its metadata, and a module by another name."""
    info = site / f"{name.replace('-', '_')}-{version}.dist-info"
    info.mkdir()
    meta = ["Metadata-Version: 2.1", f"Name: {name}", f"Version: {version}"]
    meta += [f"Requires-Dist: {r}" for r in requires]
    (info / "METADATA").write_text("\n".join(meta) + "\n")
    (info / "top_level.txt").write_text(module + "\n")
    (site / f"{module}.py").write_text("")


def test_packages(console, agent, tmp_path):
    install(tmp_path, "demo-dist", "1.2.3", "demo_mod",
            ["other-thing>=1", "extra-thing; extra == 'speed'"])
    install(tmp_path, "idle-dist", "0.1", "idle_mod")
    a = agent(code="import sys, demo_mod; print('imported', flush=True); sys.stdin.readline()",
              PYTHONPATH=str(tmp_path))
    assert a.proc.stdout.readline().strip() == "imported"
    reply = console.reply(a.session(), "packages", "ExportPackages")
    assert not reply.message.common.HasField("error")
    packages = {p.name: p for p in reply.message.body.packages}
    demo = packages["demo-dist"]
    assert demo.ecosystem == "pypi"
    assert demo.version == "1.2.3"
    assert demo.path.endswith("demo_dist-1.2.3.dist-info")
    assert list(demo.modules) == ["demo_mod"]  # imported by another name
    assert list(demo.dependencyNames) == ["other-thing"]  # not what an extra brings
    assert demo.required  # loaded
    assert not packages["idle-dist"].required
    assert all(p.ecosystem == "pypi" for p in packages.values())
