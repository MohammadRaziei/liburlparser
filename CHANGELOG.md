# Changelog

All notable changes to liburlparser are documented here. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and the project follows
[Semantic Versioning](https://semver.org/). The version of the project is the one in `include/urlparser.h`
(`URLPARSER_VERSION_MAJOR/MINOR/PATCH`); `pyproject.toml` and CMake read it from there.

The entries up to 2.1.0 were written from the git history and the release tags. Since the commit messages of the 1.x
releases are short, those entries are brief.

## [Unreleased]

## [2.3.7] - 2027-01-01

### Fixed
- A wheel of a project that builds liburlparser as a shared subproject no longer holds three copies of the library
  (`liburlparser.so`, `.so.2`, `.so.2.3.6`): any wheel build now installs a single unversioned file.

## [2.3.6] - 2026-12-31

### Fixed
- A URL that ends one character after its scheme (`direct:/`) no longer makes the parser read past the end of the text. Builds
  with `_GLIBCXX_ASSERTIONS` (the default of unoptimised builds with GCC 15) aborted there.

## [2.3.5] - 2026-12-30

### Changed
- `version.py` is replaced by [connective](https://github.com/zerocost-dev/connective) (`cnv version`).
- Used as a dependency (`add_subdirectory`, FetchContent), the C++ library no longer requires a Python interpreter
  and no longer forces `CMAKE_BUILD_TYPE=Release` on the parent project.

## [2.3.4] - 2026-12-17

### Added
- **`urlparser::append_query(url, query)` (Python: `append_query`): a URL with a query added to the one it has.** liburlparser could
  read a query but not extend one: `url` has no setters, and `resolve(url, "?...")` replaces the query and drops the fragment. A caller
  that put form data into a URL (`curl -G -d ...`) had to look for `?` and `#` itself. `append_query` joins with `&`
  (`"?a=1"` + `"q=1"` gives `"?a=1&q=1"`; an empty `"?"` or a trailing `&` takes the query as it is), keeps the fragment at
  the end and returns an empty `query`'s URL unchanged. Both arguments are used as text: the URL is not validated and the query is
  not percent-encoded (`percent_codec::encode` and `build_search_params` do that).

### Changed
- **The documentation of `ipv4` and `ipv6` now describes the library's own parsers.** The comments in `urlparser.h` and
  `ARCHITECTURE.md` still said that the platform's `inet_pton` / `InetPtonA` did the parsing. C++ tests were added for the
  strict IPv4 form (four decimal octets, no leading zeros, no shorthand or hex). The parsers themselves are the same as in
  2.3.3.

### Removed
- **Wheels for free-threaded Python 3.13 (`cp313t`).** Free-threading was experimental in 3.13, and cibuildwheel 4.x no
  longer builds it. There is no prebuilt wheel for that interpreter from this release on, so `pip` falls back to the
  sdist and compiles the extension. The `cp314t` and `cp315t` wheels and the regular wheels stay.

## [2.3.3] - 2026-11-29

### Added
- **Wheels for free-threaded Python (`cp313t`, `cp314t`, `cp315t`).** `pip install liburlparser` on a free-threaded
  interpreter used to find no wheel (the `cp312-abi3` wheel does not install there, since the stable ABI does not cover
  free-threaded builds), fell back to the sdist and compiled the extension on the user's machine. `[tool.cibuildwheel]
  build` now lists `cp314t-*` and `cp315t-*`, so every platform of the wheel matrix gets a per-version free-threaded
  wheel next to the abi3 one. `cp313t` is built by a second step of `wheels.yml` that runs cibuildwheel 3.4.1, because
  cibuildwheel 4.x rejects that selector. A regular 3.13+ interpreter still uses the `cp312-abi3` wheel. Added the
  `Programming Language :: Python :: Free Threading :: 2 - Beta` classifier.

### Changed
- **The extension module is declared free-threaded (`FREE_THREADED` in `nanobind_add_module`).** Without it, importing
  `liburlparser` on a free-threaded interpreter printed a `RuntimeWarning` and switched the GIL back on for the whole
  process. The flag has no effect on a regular build, and nanobind drops `STABLE_ABI` on a free-threaded one. The classifier
  says Beta because thread safety is covered by a smoke test with several threads, not yet by a dedicated test suite.

## [2.3.2] - 2026-11-29

### Added
- **Wheels for Windows Arm64 (`win_arm64`) and Linux aarch64 (`manylinux` and `musllinux`).** 2.3.1 shipped neither: the
  wheel matrix was `ubuntu-latest`, `macos-latest` and `windows-latest`, which build x86_64 (plus the universal2 macOS
  wheel), so `pip install liburlparser` on a Windows Arm64 PC or an Arm Linux machine fell back to the sdist and compiled
  it (issue #5 asked for the Windows one; 1.0.0 had it). `wheels.yml` now also runs on `windows-11-arm` and
  `ubuntu-24.04-arm`, so these wheels are built and tested natively. The universal2 macOS wheel is now tested on its arm64
  slice too: a `test-skip` that left it out was a leftover from the time `macos-latest` was an Intel machine.
- **`urlparser::bare_host(text)` (Python: `bare_host`): a host without the brackets of an IPv6 literal** (`"[::1]"` gives
  `"::1"`; any other text comes back unchanged). `host_text()` is the raw text and keeps them, which is what a `Host:`
  header and a rebuilt URL need. Everything that takes the host as an address or a name needs them gone: a resolver
  (`getaddrinfo("[::1]")` answers "not found"), a TLS server name, a SOCKS5 request, a proxy-bypass comparison. Callers had to
  strip the brackets by hand, and each one that forgot had a client that could not reach `http://[::1]:PORT/` (httpp's
  `connect()` was one). It works on text, so it serves a host that is held as a string (a connection's target, a `Host:`
  value, a `no_proxy` entry) and, as `bare_host(u.host_text())`, the host of a url. Returns a view into its argument. Two tests in
  `test_url.cpp`, one parametrized test in `test_url.py`.

### Changed
- **`url::default_port()` knows the SOCKS proxy schemes: `socks5` and `socks5h` are 1080** (RFC 1928; what curl uses for a proxy
  URL without a port). It was the WHATWG special schemes only, with "policy beyond that belongs to the caller", and the one such
  rule every caller needed was socks. Because `normalized()` drops a port that equals the scheme's default, `socks5://h:1080/`
  now normalizes to `socks5://h/`; a socks URL with any other port, and every scheme still outside the table (`ssh://h:22/`),
  keep their port. Two tests in `test_url.cpp`, the parametrized `test_default_port` and `test_effective_port` in `test_url.py`.
- **`url::port_or_default()` is now `url::effective_port()`** (Python: `Url.effective_port`). Same behaviour: `port()` when the URL
  names one, else the default port of its scheme, else 0. The name says what the number is for (the port a connection uses) and
  is not mistaken for a pair of the other accessors. The old name is gone, not kept as an alias: it was in 2.3.0 and 2.3.1 only.
- **The SDK inside the wheel moved to `liburlparser/sdk/`.** The package used to hold `include/`, `lib/` and `cmake/`
  directly. It now has `sdk/include`, `sdk/lib` (with the CMake package files in `sdk/lib/cmake/liburlparser`) and
  `sdk/bin`: the shape of an install prefix, and the layout of the httpp wheel. On Windows the DLL sits in `sdk/bin` and its
  import library in `sdk/lib`. The extension's rpath is `$ORIGIN/sdk/lib` (`@loader_path/sdk/lib` on macOS), and
  `__init__.py` adds `sdk/bin` to the DLL search path. `get_include_dir()`, `get_lib_dir()`, `get_cmake_dir()` and
  `find_package(liburlparser CONFIG)` follow the move; only code that built those paths by hand breaks.
  `-DURLPARSER_SHARED=ON` is also spelled out in the `cmake.args` of `pyproject.toml`, so the wheel cannot silently fall
  back to a static library.
- **Build requirements are `scikit-build-core>=0.11` and `nanobind>=2.2`** (they were 0.3.3 and 1.4.0). `wheel.py-api`
  needs the first, `STABLE_ABI` in linked mode the second.
- **CI.** Every GitHub Action is pinned to a full commit SHA, and Dependabot keeps the pins current. The release job waits
  for the C++ and Python tests, the workflow token is read-only unless a job needs more, the sdist is built into a wheel as
  a smoke test, and one failing platform no longer cancels the others.

### Fixed
- **`url::str()` and `url::normalized()` keep the `//` of a scheme that is not in the netloc table, when the url has an
  authority.** They wrote `scheme:` for every scheme outside `USES_NETLOC` and glued the host to it, so `redis://h:6379/0`
  came back as `redis:h:6379/0`, `postgres://u:p@h/db` as `postgres:u:p@h/db`, and `s3://bucket/key` as `s3:bucket/key`:
  the text parsed again as a *path*, and the host was lost. Python's `urlunsplit`, which the table is copied from, writes
  `//` whenever the netloc is not empty, and so does the WHATWG serializer. Now `//` follows the scheme when it is listed
  **or** when the url has a host, a user or a port (a helper `scheme_separator()` shared by both functions). A scheme
  without an authority is written as before: `mailto:a@b.c` and `tel:+123` keep a lone `:`. Not changed: an empty
  authority (`direct://`) is not recorded by the parser, so it is still written `direct:/`. Five tests in `test_url.cpp`
  (`StrKeepsTheSlashesOfAnUnlistedScheme...`, `AnUnlistedSchemeWithAHostSurvivesItsOwnStr`,
  `NormalizedKeepsTheSlashesOfAnUnlistedScheme...`, `StrStillWritesAColonAlone...`).
- **A wheel built from a checkout or from the sdist on Python 3.12 or newer is tagged `cp312-abi3`.** The extension is a
  stable-ABI module there, but the wheel was tagged `cp312-cp312`. CI set the ABI through an environment variable, so the
  wheels on PyPI were right and only local and from-source builds were not. `wheel.py-api = "cp312"` in `pyproject.toml`
  now does it everywhere; Python 3.10 and 3.11 still get a wheel per version.

## [2.3.1] - 2026-11-21

### Fixed
- **`url::abspath()` keeps the trailing `/`.** It used to drop it (`/dir/` came back as `/dir`), which turned a
  directory into a file name and made a client that builds its request line from `abspath()` ask for `/dir` when the
  URL said `/dir/`. RFC 3986 section 5.2.4 and the WHATWG URL standard keep it, and `/dir` and `/dir/` are different
  resources. Now `/a/` stays `/a/`, and a path that ends in a dot segment ends in `/` too: `/a/b/..` is `/a/` and
  `/a/b/.` is `/a/b/`. Repeated slashes still collapse (`/a//` is `/a/`), and the root is still `/`. The fast path
  `path_is_already_normalized()` no longer treats a trailing `/` as something to trim, so the common case stays a straight
  copy. The old `AbspathDropsTrailingSlashOnNonRootPath` test is replaced by `AbspathKeepsTrailingSlash` and
  `AbspathKeepsTheDirectoryAfterADotSegment`, and the reference implementation in `test_abspath_property.cpp` follows
  the same rule.
- **`url::normalized()` follows.** It builds its path from `abspath()`, so `https://h/a/` normalizes to `https://h/a/`
  and no longer equals the normalization of `https://h/a`. That was a documented difference from ada's
  `normalize_url()`; for the trailing slash it is gone (collapsing repeated slashes is still a difference). Code that used
  `normalized()` as a key and wants `/a` and `/a/` to be the same must trim the slash itself.

## [2.3.0] - 2026-11-15

### Added
- **`URLPARSER_API`**, the export macro for every public symbol in `urlparser.h` (classes, `operator<<`, the free
  functions of `percent_codec`, `idna`, `resolve` and `build_search_params`). The library can now be built as a shared
  library with hidden default visibility (and as a DLL on Windows). `URLPARSER_STATIC` makes it expand to nothing;
  CMake defines it for you.
- **`URLPARSER_SHARED`** CMake option. It is ON for the wheel build, so the wheel now ships a shared
  `liburlparser.so` / `.dylib` / `.dll` in `liburlparser/lib/`, and several C++ packages that link it share one copy
  of the parser at run time. It is OFF otherwise, so `add_subdirectory()` and `FetchContent` keep getting a static
  library. The extension module finds the library through `$ORIGIN/lib` (`@loader_path/lib` on macOS); on Windows
  `liburlparser/__init__.py` calls `os.add_dll_directory()`.
- **`URLPARSER_PSL`** CMake option (default ON). OFF embeds no Public Suffix List and never downloads it: the
  library is about 340 KB smaller and `hostname::suffix()` is just the last label.
- `url::default_port(scheme)` and `url::port_or_default()` (also in Python as `Url.default_port()` and
  `Url.port_or_default`). The table is the one `normalized()` already used (http 80, https 443, ws 80, wss 443, ftp 21).
- `url::username()` and `url::password()` (also in Python): the two halves of `userinfo()`, raw and still
  percent-encoded.
- `url(const std::string&)` and `url(const char*)` constructors next to the `string_view` one. A `std::string` or a string
  literal now converts to a `url` implicitly, so a function taking `const urlparser::url&` can be called as
  `f("http://example.com/")` (before, that was two user conversions and did not compile; `url u(some_string)` always did).
- `url(const std::string&)` and `url(const char*)` constructors next to the `string_view` one. A `std::string` or a string
  literal now converts to a `url` implicitly, so a function taking `const urlparser::url&` can be called as
  `f("http://example.com/")` (before, that was two user conversions and did not compile; `url u(some_string)` always did).
- `test_liburlparser_linked`: `tests/cpp/test_link_check.cpp` built alone against the real `liburlparser::urlparser`
  target. With `-DURLPARSER_SHARED=ON` it fails to link when a public symbol lacks `URLPARSER_API`.

### Changed
- The Public Suffix List is fetched at configure time only when liburlparser is the top-level project. As a
  dependency it embeds the tracked copy and no longer rewrites a file inside the consumer's source tree.
- `CMAKE_WINDOWS_EXPORT_ALL_SYMBOLS` is gone, the export macro replaces it.
- **C++ tests.** `tests/cpp/` now holds only utest `test_*.cpp` files plus the shared helper header, which is renamed
  from `common.h` to `conftest.h` (like `tests/python/conftest.py`). `fuzz_abspath.cpp` is now the utest
  `test_abspath_property.cpp` (seed 42 and 300000 iterations by default; `URLPARSER_FUZZ_SEED` and
  `URLPARSER_FUZZ_ITERATIONS` change them), and `perf_regression_guard.cpp` moved to `tests/perf/` because it times code
  and must always be built with `-O3`. With `-DURLPARSER_PSL=OFF` the tests that need the Public Suffix List are
  compiled out and a `NoPslTest` checks that mode instead.
- A shared build is only as fast as the static one because of `-fvisibility-inlines-hidden` (see ARCHITECTURE.md,
  section 7). The CMake target keeps that flag.

## [2.2.0] - 2026-11-09

### Changed
- **The CMake package namespace is now `liburlparser::`, like the package.** The public target is
  `liburlparser::urlparser`, the same name from `add_subdirectory()`, `FetchContent` and
  `find_package(liburlparser CONFIG)`. A CMake package should export its targets under its own name, and the
  package is `liburlparser` (`liburlparserConfig.cmake`, `python -m liburlparser --cmake-dir`). **Breaking:** the
  2.1.0 name `urlparser::urlparser` is gone and there is no alias for it. Change `target_link_libraries(... urlparser::urlparser)` to
  `liburlparser::urlparser`. The C++ namespace (`urlparser::url`, `urlparser::host`) is unchanged.
- The `example` program is built only when liburlparser is the top-level project, like the tests and the docs, so it is
  not compiled for nothing when the library is a dependency.

### Fixed
- **Using liburlparser from another scikit-build-core project failed.** `SKBUILD` is defined for the whole build, so a
  project that pulled liburlparser in with `add_subdirectory()` or `FetchContent` made it believe it was itself the wheel
  being built: it tried to build its own nanobind module (and failed when nanobind was not installed) or stopped
  with `RETURN()` before the example, tests and docs. The check is now "`SKBUILD` is defined **and** liburlparser is the
  top-level project". The 2.0.0 release had a guard for this (`c140ea4`); the CMake refactor of 2.1.0 (`ac6ac03`)
  dropped it.

## [2.1.0] - 2026-10-03

### Added
- **`find_package(liburlparser CONFIG)`.** The core is a static library that is installed with its headers and a CMake
  package (`liburlparserConfig.cmake`, targets, version file, and `liburlparserPaths.cmake` with the absolute library
  and include paths). The Python wheel carries the same tree (`include/`, `lib/`, `cmake/`), and
  `python -m liburlparser --cmake-dir` / `--include-dir` / `--lib-dir` print the paths, the way `python -m nanobind --cmake_dir` does.
  `examples/find_liburlparser_via_python` shows it.
- **IDNA normalization and percent codec APIs.**
- **scp-like git URLs** (`user@host:path/repo.git`) are parsed.
- **`url::normalized()`** returns a canonical serialization of a URL.
- Benchmarks: `search_params` against ada, a reproducible comparison of the PSL structures, benchmark artifacts kept apart
  from the committed results, and an HTML report target.

### Changed
- **The CMake targets are unified.** The historical aliases `url::base` and `liburlparser::core` are replaced by the one
  public alias `urlparser::urlparser`, and `install(EXPORT)` uses the same name. (**Breaking** for anyone who linked the old aliases;
  renamed again in 2.2.0.)
- The standalone `idna.cpp` and `percent_codec.cpp` are merged into `urlparser.cpp`, and stale files left from the
  header/source consolidation were removed.
- The bundled `public_suffix_list.dat` is the 2026-09-08 version.
- CI: cibuildwheel is updated.

### Performance
- AVX2 scanning for the authority of a URL.
- PSL suffix matching tracks the maximum rule depth, and the truncation scan in `suffix_of` and the TLD suffix are bounded
  by the maximum length (an O(1) check instead of an O(n) scan).
- A fast path with interned keys when a `Hostname` is extracted to a Python dict.

## [2.0.0] - 2026-09-11

### Added
- **Public Suffix List support.** A `psl` class (a singleton that tracks the version of its data) matches suffixes; the
  list is embedded into the library when CMake configures, and a configure step refreshes the tracked
  `public_suffix_list.dat` in place when it can download a newer one.
- **`host`** parsing and classification, with constructor overloads and `string&&` overloads of `host::from_url` and
  `url::extract_host`. Cross-platform IP address parsing replaces the platform-specific code.
- **Version macros** `URLPARSER_VERSION_*` and a version class (the prefix was renamed from `LIBURLPARSER_`); CMake reads the version from the
  header.
- SIMD scanning in `find_first_of_3` (AVX2, SSE2, NEON).
- Python: a static `Url.extract_dict`, built from reusable `to_dict` helpers.
- Tooling: coverage reports for C++ and Python, leak checks with pytest-memray, benchmark and profiling targets, standalone
  benchmarks (also against ada), Sphinx documentation for the Python API, a CLI reference, and architecture notes.

### Changed
- **liburlparser is a static library**, built with position-independent code, and the default build type is Release.
- nanobind ABI handling for Python 3.12 and later.
- The googletest and doxygen-awesome-css submodules are removed, and the `online` extra is gone (the PSL update uses `urllib`).
- Tests and docs are built only when liburlparser is the top-level project, and a vendored copy does not build its Python
  bindings.
- The implementation of the suffix table is hidden behind a forward declaration.

### Fixed
- Windows compatibility (pull request #4, by CKCat).
- Regression tests for earlier URL parsing bugs.

### Performance
- Extra capacity for URL fields, a faster `host` constructor, and the suffix position is computed by arithmetic.

## [1.6.1] - 2025-10-24

### Changed
- The CLI logic is refactored and covered by tests, and `flatten_dict` moved to the utils module.
- The release workflow and the wheel builds are improved (`test_cli_subprocess` is excluded in CI).

## [1.6.0] - 2025-05-04

### Added
- `--parts` option of the command line, and the top-level domain (TLD) of a host.
- The Public Suffix List file.
- Doxygen documentation (main page with logo and architecture diagram, doxygen-awesome theme) and the Python documentation,
  published to GitHub Pages.

## [1.5.0] - 2024-10-18

### Changed
- The project architecture changed, and the CI runs all tests (C++ and Python).
- Build requirements are managed with pip-tools; ruff fixes.

## [1.4.6] - 2024-02-11

### Changed
- macOS is built in CI, the build system changed, and the README got badges.

## [1.4.5] - 2023-11-28

### Changed
- The Doxygen project information is read from `pyproject.toml`, and the release workflow uploads the release assets.

## [1.4.4] - 2023-11-23

### Changed
- The C++ tests moved to googletest and were rewritten as parametrized tests, like the Python ones; C++ and Python
  tests are separate. The wheel files are created.

## [1.4.3] - 2023-11-19

### Fixed
- A file lock lets the tests run in parallel.

## [1.4.2] - 2023-11-13

### Changed
- `shared_ptr` replaces `unique_ptr`, since every method is const.

### Fixed
- The `fulldomain` problem, and the host name was removed again.

## [1.4.1] - 2023-11-11

### Added
- C++ tests with gtest and gmock.
- A fast `hostName` that does not parse the host string (with a known problem with `ignore_www`).

### Changed
- The PSL is held as data instead of a pointer (fixes the pointer-to-data conversion), and `requests` became an optional
  dependency (the `online` extra).

## [1.4.0] - 2023-11-08

### Changed
- `urlparser.cpp` is split into a host part and a url part, a url holds its host through a pointer, and the lazy
  calculation uses a smart pointer.

### Fixed
- Problems with the operators; the move constructor and assignment were removed.

## [1.3.0] - 2023-11-05

### Fixed
- `fulldomain` in the substring step; accessibility of the class; test and linter issues. An automatic correction was
  tried and removed.

## [1.2.1] - 2023-10-10

### Fixed
- The `fulldomain` issue.

## [1.2.0] - 2023-10-09

### Changed
- The `fulldomain` attribute was updated.

## [1.1.0] - 2023-07-23

### Added
- The `ignore_www` option for subdomains.

## [1.0.2] - 2023-07-22

### Added
- A Ruff lint check.

## [1.0.1] - 2023-07-21

### Fixed
- `pyproject.toml` and the wheels workflow.

## [1.0.0] - 2023-07-21

First tagged release. The history before it is mostly the setup of the wheel builds with cibuildwheel (PyPy excluded).

[2.3.7]: https://github.com/mohammadraziei/liburlparser/compare/v2.3.6...v2.3.7
[2.3.6]: https://github.com/mohammadraziei/liburlparser/compare/v2.3.5...v2.3.6
[2.3.5]: https://github.com/mohammadraziei/liburlparser/compare/v2.3.4...v2.3.5
[2.3.4]: https://github.com/mohammadraziei/liburlparser/compare/v2.3.3...v2.3.4
[2.3.3]: https://github.com/mohammadraziei/liburlparser/compare/v2.3.2...v2.3.3
[2.3.2]: https://github.com/mohammadraziei/liburlparser/compare/v2.3.1...v2.3.2
[2.3.1]: https://github.com/mohammadraziei/liburlparser/compare/v2.2.0...v2.3.1
[2.2.0]: https://github.com/mohammadraziei/liburlparser/compare/v2.1.0...v2.2.0
[2.1.0]: https://github.com/mohammadraziei/liburlparser/compare/v2.0.0...v2.1.0
[2.0.0]: https://github.com/mohammadraziei/liburlparser/compare/v1.6.1...v2.0.0
[1.6.1]: https://github.com/mohammadraziei/liburlparser/compare/v1.6.0...v1.6.1
[1.6.0]: https://github.com/mohammadraziei/liburlparser/compare/v1.5.0...v1.6.0
[1.5.0]: https://github.com/mohammadraziei/liburlparser/compare/v1.4.6...v1.5.0
[1.4.6]: https://github.com/mohammadraziei/liburlparser/compare/v1.4.5...v1.4.6
[1.4.5]: https://github.com/mohammadraziei/liburlparser/compare/v1.4.4...v1.4.5
[1.4.4]: https://github.com/mohammadraziei/liburlparser/compare/v1.4.3...v1.4.4
[1.4.3]: https://github.com/mohammadraziei/liburlparser/compare/v1.4.2...v1.4.3
[1.4.2]: https://github.com/mohammadraziei/liburlparser/compare/v1.4.1...v1.4.2
[1.4.1]: https://github.com/mohammadraziei/liburlparser/compare/v1.4.0...v1.4.1
[1.4.0]: https://github.com/mohammadraziei/liburlparser/compare/v1.3.0...v1.4.0
[1.3.0]: https://github.com/mohammadraziei/liburlparser/compare/v1.2.1...v1.3.0
[1.2.1]: https://github.com/mohammadraziei/liburlparser/compare/v1.2.0...v1.2.1
[1.2.0]: https://github.com/mohammadraziei/liburlparser/compare/v1.1.0...v1.2.0
[1.1.0]: https://github.com/mohammadraziei/liburlparser/compare/v1.0.2...v1.1.0
[1.0.2]: https://github.com/mohammadraziei/liburlparser/compare/v1.0.1...v1.0.2
[1.0.1]: https://github.com/mohammadraziei/liburlparser/compare/v1.0.0...v1.0.1
[1.0.0]: https://github.com/mohammadraziei/liburlparser/releases/tag/v1.0.0
