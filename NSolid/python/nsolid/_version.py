try:
    # The version the native module was built as: a wheel's, or the version
    # of the agent bundled with NodeSource's CPython, which has no metadata.
    from _nsolid import __version__
except Exception:  # running from a source tree without the module
    try:
        from importlib.metadata import version as _version

        __version__ = _version("nsolid")
    except Exception:
        __version__ = "0.0.0+dev"
