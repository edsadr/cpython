try:
    from importlib.metadata import version as _version

    __version__ = _version("nsolid")
except Exception:  # running from a source tree
    __version__ = "0.0.0+dev"
