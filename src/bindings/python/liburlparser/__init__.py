from __future__ import annotations

import os as _os
import sys as _sys

_pkg_dir = _os.path.dirname(__file__)

# The wheel ships the C++ core as a shared library inside sdk/ next to this file:
# sdk/bin, sdk/include, sdk/lib (and sdk/lib/cmake/liburlparser), the shape of an SDK
# install prefix. Linux and macOS find the library through the extension's rpath
# ($ORIGIN/sdk/lib, @loader_path/sdk/lib); Windows has no rpath, so sdk/bin (the DLL)
# is added to the DLL search path before the extension is imported.
_sdk_dir = _os.path.join(_pkg_dir, "sdk")
_lib_dir = _os.path.join(_sdk_dir, "lib")
_bin_dir = _os.path.join(_sdk_dir, "bin")
if _sys.platform == "win32" and hasattr(_os, "add_dll_directory"):
    if _os.path.isdir(_bin_dir):
        _os.add_dll_directory(_bin_dir)

from .core import Host, Hostname, IPv4, IPv6, ScpUrl, GitUrl, Url, __doc__, __version__, psl, quote, unquote, resolve, normalize, build_search_params, bare_host, append_query  # noqa: E402


def get_include_dir() -> str:
    """Directory containing urlparser.h, for a plain compiler ``-I`` flag."""
    return _os.path.join(_sdk_dir, "include")


def get_lib_dir() -> str:
    """Directory containing the compiled C++ library (the shared liburlparser, plus its
    import library on Windows)."""
    return _lib_dir


def get_cmake_dir() -> str:
    """Directory containing liburlparserConfig.cmake, for
    ``find_package(liburlparser CONFIG)``."""
    return _os.path.join(_lib_dir, "cmake", "liburlparser")


__all__ = [
    "Host",
    "Hostname",
    "IPv4",
    "IPv6",
    "ScpUrl",
    "GitUrl",
    "Url",
    "__doc__",
    "__version__",
    "psl",
    "quote",
    "unquote",
    "resolve",
    "normalize",
    "build_search_params",
    "bare_host",
    "append_query",
    "get_include_dir",
    "get_lib_dir",
    "get_cmake_dir",
]
