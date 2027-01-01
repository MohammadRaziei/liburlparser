cmake_minimum_required(VERSION 3.19)

option(BUILD_PYTHON "export python module" off)

set(CMAKE_CXX_STANDARD 17 CACHE STRING "C++ version selection")
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)


list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_LIST_DIR}/cmake")
include(DynamicVersion)

extract_version_string(
    HEADER_FILE ${CMAKE_CURRENT_LIST_DIR}/include/urlparser.h
    VERSION_PREFIX URLPARSER_
    OUTPUT_VAR PROJECT_VERSION
)


# Only as the top-level project: a consumer chooses its own build type.
if(NOT CMAKE_BUILD_TYPE AND CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()



project(liburlparser LANGUAGES CXX VERSION ${PROJECT_VERSION})
message(STATUS "Project: ${PROJECT_NAME}@v${PROJECT_VERSION}")
# Kept for docs/cpp templates (Doxyfile.in, footer.html.in) that still
# reference @PyProject_VERSION@.
set(PyProject_VERSION ${PROJECT_VERSION})

if (MSVC)
    add_compile_options(/EHsc)
endif()
if (CYGWIN OR UNIX)
    add_compile_definitions(_GNU_SOURCE)
endif()


# URLPARSER_SKBUILD is true only when liburlparser itself is the scikit-build-core
# project being built (the wheel build). SKBUILD alone is not enough: it is also
# defined when another scikit-build-core project (e.g. httpp) pulls this one in with
# add_subdirectory() or FetchContent, and then it must behave as a plain C++ library:
# no nanobind module, no early RETURN() before the liburlparser::urlparser target and the tests.
if(DEFINED SKBUILD AND CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(URLPARSER_SKBUILD ON)
else()
    set(URLPARSER_SKBUILD OFF)
endif()

# URLPARSER_SHARED: build the C++ core as a shared library instead of a static one.
# On by default for the wheel build (the wheel ships liburlparser.so/.dylib/.dll next
# to the Python extension, so every package that links it shares one copy at run time);
# off otherwise, so FetchContent/add_subdirectory consumers keep getting a static
# library. Public symbols carry URLPARSER_API (include/urlparser.h) either way.
option(URLPARSER_SHARED "Build liburlparser as a shared library" ${URLPARSER_SKBUILD})

# URLPARSER_PSL: embed the Public Suffix List (about 330 KB of data, used by
# hostname::suffix()/domain()/subdomain() and psl). With OFF nothing is embedded: the
# list stays empty (psl::is_loaded() is false and hostname::suffix() is just the last
# label, "uk" for "example.co.uk"), the library is about 340 KB smaller and the
# configure step never touches the network. Everything else (url, ipv4, ipv6,
# percent_codec, idna, resolve) is unaffected.
option(URLPARSER_PSL "Embed the Public Suffix List" ON)

# Python is needed for the bindings and for the top-level project (tests, docs), not to use the C++ library as a dependency.
if(URLPARSER_SKBUILD OR BUILD_PYTHON OR CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
endif()

if(URLPARSER_SKBUILD)
    set(PYTHON_PROJECT_NAME "${SKBUILD_PROJECT_NAME}")
elseif(BUILD_PYTHON)
    set(PYTHON_PROJECT_NAME "${CMAKE_BINARY_DIR}")

    execute_process(
            COMMAND "${Python3_EXECUTABLE}" -m nanobind --cmake_dir
            OUTPUT_STRIP_TRAILING_WHITESPACE
            OUTPUT_VARIABLE NB_DIR
            ERROR_QUIET
            RESULT_VARIABLE NANOBIND_CHECK_RESULT
    )

    if(NOT NANOBIND_CHECK_RESULT EQUAL 0 OR NOT NB_DIR)
        message(WARNING "nanobind not found for ${Python3_EXECUTABLE}.")
        message(WARNING "Please install build requirements with: pip install -r requirements-dev.txt")
    else()
        message(STATUS "Found NanoBind at ${NB_DIR}")
        list(APPEND CMAKE_PREFIX_PATH "${NB_DIR}")
    endif()
endif()


# Public Suffix List. With URLPARSER_PSL=ON the top-level project tries a fresh
# download on every configure (cached per build directory via a marker file - see
# cmake/PublicSuffixList.cmake for why), overwriting the one real, tracked copy at
# src/public_suffix_list.dat in place; on a failed download it just warns and keeps
# that file. The URL itself lives in a single place: URLPARSER_PUBLIC_SUFFIX_LIST_URL
# in include/urlparser.h. When liburlparser is only a dependency (add_subdirectory,
# FetchContent, a git submodule) it never downloads: that would rewrite a file inside
# the consumer's source tree, so the tracked copy is embedded as it is.
if(URLPARSER_PSL)
    if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
        include(${PROJECT_SOURCE_DIR}/cmake/PublicSuffixList.cmake)
        fetch_public_suffix_list(
            HEADER_FILE ${PROJECT_SOURCE_DIR}/include/urlparser.h
            VERSION_PREFIX URLPARSER_
            TARGET_FILE ${PROJECT_SOURCE_DIR}/src/public_suffix_list.dat
            OUTPUT_VAR PUBLIC_SUFFIX_LIST_DAT
            URL_OUTPUT_VAR PUBLIC_SUFFIX_LIST_URL
        )
    else()
        set(PUBLIC_SUFFIX_LIST_DAT ${PROJECT_SOURCE_DIR}/src/public_suffix_list.dat)
    endif()
else()
    set(PUBLIC_SUFFIX_LIST_DAT ${CMAKE_CURRENT_BINARY_DIR}/public_suffix_list_disabled.dat)
    file(WRITE ${PUBLIC_SUFFIX_LIST_DAT} "// VERSION: disabled (URLPARSER_PSL=OFF)\n")
    message(STATUS "Public Suffix List: disabled (URLPARSER_PSL=OFF)")
endif()


file(GLOB SOURCES ${PROJECT_SOURCE_DIR}/src/*.cpp)

# Embed the PSL data file into a C++ header at CONFIGURE time (so it exists
# right after `cmake -B build`, not only after the first build). This
# removes the need to ship/locate a .dat file at runtime entirely.
include(${PROJECT_SOURCE_DIR}/cmake/EmbedFile.cmake)
set(GENERATED_HEADERS_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(PUBLIC_SUFFIX_LIST_DAT_H "${GENERATED_HEADERS_DIR}/public_suffix_list_dat.h")
embed_file_as_string(
        "${PUBLIC_SUFFIX_LIST_DAT}"
        "${PUBLIC_SUFFIX_LIST_DAT_H}"
        "templates"
        "public_suffix_list_dat"
)


# --- C++ core library (static) ---
# Built in every mode (including scikit-build), so the Python extension
# links the very same library that gets shipped to C++ consumers.
# Install layout: the wheel carries an SDK inside the `liburlparser` package,
# `liburlparser/sdk/{bin,include,lib}` - the shape of an install prefix, the same as
# httpp's wheel (see get_cmake_dir() in the Python package); a plain
# `cmake --install` uses the usual prefix layout.
if(URLPARSER_SKBUILD)
    set(_urlparser_lib_dest   liburlparser/sdk/lib)
    set(_urlparser_bin_dest   liburlparser/sdk/bin)   # the Windows DLL; its import library stays in sdk/lib
    set(_urlparser_inc_dest   liburlparser/sdk/include)
    set(_urlparser_cmake_dest liburlparser/sdk/lib/cmake/liburlparser)
else()
    set(_urlparser_lib_dest   lib)
    set(_urlparser_bin_dest   bin)
    set(_urlparser_inc_dest   include)
    set(_urlparser_cmake_dest lib/cmake/liburlparser)
endif()

if(URLPARSER_SHARED)
    add_library(urlparser SHARED ${SOURCES})
    # dllexport while compiling the library itself; consumers get dllimport.
    target_compile_definitions(urlparser PRIVATE URLPARSER_BUILDING)
    if(NOT DEFINED SKBUILD)
        # A plain install gets the usual liburlparser.so.2 -> liburlparser.so.2.3.0
        # chain. A wheel cannot hold symlinks, so any wheel build (ours, or that of a
        # project building us as a subproject) keeps one plain file.
        set_target_properties(urlparser PROPERTIES
            VERSION ${PROJECT_VERSION}
            SOVERSION ${PROJECT_VERSION_MAJOR})
    endif()
else()
    add_library(urlparser STATIC ${SOURCES})
    # Static: URLPARSER_API must be empty for everyone who compiles against the
    # header, so the definition travels with the target (and its installed export).
    target_compile_definitions(urlparser PUBLIC URLPARSER_STATIC)
endif()
message(STATUS "liburlparser: URLPARSER_SHARED=${URLPARSER_SHARED} URLPARSER_PSL=${URLPARSER_PSL}")
# The public target is `liburlparser::urlparser` - the same name whether the
# library comes from FetchContent/add_subdirectory (this alias) or from an
# installed package (find_package(liburlparser), exported below).
add_library(liburlparser::urlparser ALIAS urlparser)

set_target_properties(urlparser PROPERTIES
    POSITION_INDEPENDENT_CODE ON        # linked into the Python extension
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    EXPORT_NAME urlparser               # installed as liburlparser::urlparser (see install(EXPORT))
    OUTPUT_NAME urlparser               # liburlparser.a / urlparser.lib
)
target_include_directories(urlparser
    PUBLIC
        $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${_urlparser_inc_dest}>
    PRIVATE
        ${PROJECT_SOURCE_DIR}/src
        ${GENERATED_HEADERS_DIR})


if(DEFINED PYTHON_PROJECT_NAME)
    # Try to import all Python components potentially needed by nanobind
    #set(Python3_FIND_STRATEGY LOCATION)
    find_package(Python 3.10
            REQUIRED COMPONENTS Interpreter Development.Module
            OPTIONAL_COMPONENTS Development.SABIModule)
    # Import nanobind through CMake's find_package mechanism
    find_package(nanobind CONFIG REQUIRED)

    set(NB_MODULE _urlparser_py)

    # Linked STABLE_ABI needs Python >= 3.12 (nanobind's floor for the
    # in-process stable ABI). Below that, build a regular per-version
    # extension instead of reaching for split-mode (STABLE_ABI +
    # BACKEND_MODULE): split-mode ships no nanobind runtime in the wheel
    # itself and instead depends on a separate 'nanobind-backend' package
    # at import time - a package that, in practice, isn't reliably
    # available for every interpreter/platform combination our CI builds
    # (manylinux cp310 in particular), so installs can fail outright with
    # "No matching distribution found for nanobind-backend". Linking the
    # nanobind runtime straight into the extension avoids that dependency
    # entirely, at the cost of one wheel per Python minor version below 3.12.
    if(Python_VERSION VERSION_GREATER_EQUAL "3.12")
        set(NB_ABI_ARGS STABLE_ABI)
    else()
        set(NB_ABI_ARGS)
    endif()

    # FREE_THREADED declares the module safe to import on a free-threaded (3.13t+) interpreter, so
    # importing it does not turn the GIL back on. nanobind ignores it on a regular build, and drops
    # STABLE_ABI on a free-threaded one (no abi3 wheel exists there): those get a per-version wheel.
    list(APPEND NB_ABI_ARGS FREE_THREADED)

    # We are now ready to compile the actual extension module
    nanobind_add_module(
            # Name of the extension
            ${NB_MODULE}

            ${NB_ABI_ARGS}

            # Source code goes here
            ${PROJECT_SOURCE_DIR}/src/bindings/python/binding_py.cpp
    )

    target_link_libraries(${NB_MODULE} PRIVATE urlparser)

    if(URLPARSER_SHARED)
        # In the wheel the module sits in liburlparser/ and the library in
        # liburlparser/sdk/lib/ (see _urlparser_lib_dest). On Windows there is no rpath:
        # liburlparser/__init__.py adds liburlparser/sdk/bin with os.add_dll_directory().
        if(APPLE)
            set_target_properties(${NB_MODULE} PROPERTIES INSTALL_RPATH "@loader_path/sdk/lib")
        elseif(UNIX)
            set_target_properties(${NB_MODULE} PROPERTIES INSTALL_RPATH "$ORIGIN/sdk/lib")
        endif()
    endif()

    if(URLPARSER_SKBUILD)
        install(TARGETS ${NB_MODULE}
                CONFIGURATIONS Release
                LIBRARY DESTINATION
                ${PYTHON_PROJECT_NAME})
    else()
        file(COPY ${PROJECT_SOURCE_DIR}/src/bindings/python/${PROJECT_NAME} DESTINATION ${PYTHON_PROJECT_NAME})

        set_target_properties(${NB_MODULE} PROPERTIES LIBRARY_OUTPUT_DIRECTORY ${PYTHON_PROJECT_NAME}/${PROJECT_NAME})
    endif()
endif()

# --- install: find_package(liburlparser CONFIG) -> liburlparser::urlparser ---
include(CMakePackageConfigHelpers)
install(TARGETS urlparser EXPORT liburlparserTargets
    ARCHIVE DESTINATION ${_urlparser_lib_dest}
    LIBRARY DESTINATION ${_urlparser_lib_dest}
    RUNTIME DESTINATION ${_urlparser_bin_dest})
install(DIRECTORY include/ DESTINATION ${_urlparser_inc_dest})
install(EXPORT liburlparserTargets
    FILE liburlparserTargets.cmake
    NAMESPACE liburlparser::
    DESTINATION ${_urlparser_cmake_dest})

# urlparser_LIB_PATH / urlparser_INCLUDE_PATH for consumers that want plain
# paths. The exact artifact name (liburlparser.a, urlparser.lib, ...) is only
# known to the generator, so the file is produced with file(GENERATE) - the
# generator expression is resolved when the build system is generated, and the
# result is installed next to the package config. Paths are written relative
# to the installed file itself, so the package stays relocatable.
file(RELATIVE_PATH _urlparser_rel_lib "/_/${_urlparser_cmake_dest}" "/_/${_urlparser_lib_dest}")
file(RELATIVE_PATH _urlparser_rel_inc "/_/${_urlparser_cmake_dest}" "/_/${_urlparser_inc_dest}")
string(REGEX REPLACE "/+$" "" _urlparser_rel_lib "${_urlparser_rel_lib}")
string(REGEX REPLACE "/+$" "" _urlparser_rel_inc "${_urlparser_rel_inc}")
file(GENERATE
    OUTPUT ${PROJECT_BINARY_DIR}/liburlparserPaths.cmake
    CONTENT
"# Generated by liburlparser's CMakeLists.txt - do not edit.
get_filename_component(urlparser_LIB_PATH
    \"\${CMAKE_CURRENT_LIST_DIR}/${_urlparser_rel_lib}/$<TARGET_LINKER_FILE_NAME:urlparser>\" ABSOLUTE)
get_filename_component(urlparser_INCLUDE_PATH
    \"\${CMAKE_CURRENT_LIST_DIR}/${_urlparser_rel_inc}\" ABSOLUTE)
")

write_basic_package_version_file(
    ${PROJECT_BINARY_DIR}/liburlparserConfigVersion.cmake
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion)
install(FILES
    ${PROJECT_SOURCE_DIR}/cmake/liburlparserConfig.cmake
    ${PROJECT_BINARY_DIR}/liburlparserPaths.cmake
    ${PROJECT_BINARY_DIR}/liburlparserConfigVersion.cmake
    DESTINATION ${_urlparser_cmake_dest})

if(URLPARSER_SKBUILD)
    RETURN()
endif()

# The example is only for the top-level build; as a dependency it would just be compiled for nothing.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    add_executable(example examples/main.cpp)
    target_link_libraries(example PRIVATE liburlparser::urlparser)
endif()

enable_testing()
find_package(Threads REQUIRED)

# Only build tests/docs when liburlparser is the top-level project. When
# it's pulled in as a dependency (e.g. FetchContent from benchmarks/ or a
# consumer's own build), building its entire test suite and documentation
# pipeline as a side effect is wasted work - and tests/docs assume they can
# write into this source tree (public_suffix_list.dat, docs/out, coverage),
# which isn't guaranteed when embedded read-only inside another build.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/tests)
    add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/docs)
endif()



