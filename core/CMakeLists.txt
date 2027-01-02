cmake_minimum_required(VERSION 3.20)

# Product version (semver from annotated git tags). Included BEFORE project() so
# project(VERSION) carries the same numbers the generated header does. Shared
# verbatim with the root CMakeLists.txt: core/ is also configured standalone
# (`cmake -S core -B core/build-occt-linux`), where the root file never runs, and
# two copies of the derive logic would drift.
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/ChudwareVersion.cmake")
chudware_version_derive()

# project(VERSION) accepts only a numeric triple; CHUDWARE_VERSION may carry a
# prerelease suffix (CHUDWARE_VERSION_OVERRIDE, e.g. 0.1.0-beta.3), which belongs
# in the generated header but cannot reach project().
project(chudware_core VERSION ${CHUDWARE_VERSION_MAJOR}.${CHUDWARE_VERSION_MINOR}.${CHUDWARE_VERSION_PATCH} LANGUAGES C CXX)  # C enabled for chudware_miniz (miniz.c); the VS generator
                                     # tolerates an implicit C, but Ninja/Make + GCC/Clang need it explicit.
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
include(cmake/Ccache.cmake)
include(cmake/CompilePools.cmake)
# Large native sources measured at roughly 1-3 GiB per compiler on GCC -O3.
chudware_limit_heavy_compiles(
  doc/session_io.cpp doc/document.cpp api/libchudware.cpp
  solver/nsolve.cpp mate/mate.cpp sketch/sketch.cpp
  sim/fea_static.cpp sim/fea_modal.cpp sim/fea_run.cpp
  tests/test_topopt_model.cpp)
include(cmake/EmbedFirmwareBuses.cmake)

# The new pure-C++ engine (libchudware). Wave 1 = the constraint solver core; later
# waves add doc/geom (OCCT) and sim (CUDA). Built standalone here so the solver is
# the cleanest possible beachhead — no OCCT, no GUI, no FFI. The host will
# add_subdirectory(core) once a subsystem reaches parity (see docs plan).

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Developer checkouts may execute source-backed sidecars and built-in prompt files.
# Release builders set this OFF; production code has no runtime bypass.
option(CHUDWARE_DEVELOPER_BUILD "Enable source-backed developer execution paths" ON)
if(CHUDWARE_DEVELOPER_BUILD)
  add_compile_definitions(CHUDWARE_DEVELOPER_BUILD=1)
endif()


# Build all static libs position-independent so they can be linked into the libchudware
# SHARED library on ELF platforms (Linux/macOS): GCC/Clang reject non-PIC .o in a .so
# ("recompile with -fPIC"). No-op on MSVC (DLLs are inherently relocatable).
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

set(CHUDWARE_SESSION_SOURCES
  doc/session.cpp
  doc/session_assembly.cpp
  doc/session_evaluate.cpp
  doc/session_io.cpp
  doc/session_motion.cpp
  doc/session_ops.cpp
  doc/session_query.cpp
  doc/session_rebuild.cpp
  doc/session_render.cpp
  doc/session_sketch.cpp
  doc/session_sketch_ops.cpp)
set(CHUDWARE_DOCUMENT_TEST_SOURCES
  tests/test_document.cpp
  tests/test_document_features.cpp
  tests/test_document_history.cpp
  tests/test_document_modeling.cpp
  tests/test_document_operations.cpp
  tests/test_document_references.cpp
  tests/test_document_sketch.cpp)
if(MSVC)
  add_compile_options(/utf-8 /MP)
  # JSON-heavy document persistence (and its doctest suite, once LTO's /GL no longer
  # defers codegen) and the Eigen-heavy static solver exceed the normal COFF section count.
  set_source_files_properties(${CHUDWARE_SESSION_SOURCES} ${CHUDWARE_DOCUMENT_TEST_SOURCES} sim/fea_static.cpp
    PROPERTIES COMPILE_OPTIONS /bigobj)
endif()

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

# <build>/generated/api/chudware_version.h. Generated into the BUILD tree rather
# than the source tree so `git status` stays clean and two trees configured from
# the same checkout cannot fight over one file. Adding <build>/generated to a
# target's include path makes `#include "api/chudware_version.h"` resolve exactly
# the way `#include "api/libchudware.h"` resolves from ${CMAKE_CURRENT_SOURCE_DIR}.
chudware_version_header("${CMAKE_BINARY_DIR}/generated")
set(CHUDWARE_GENERATED_INCLUDE_DIR "${CMAKE_BINARY_DIR}/generated")

# Link-time optimization (IPO/LTO). OFF by default: it's a large link-time + memory hit with
# the OCCT-linked libchudware, and normal dev/gate builds don't need it. Turn on for release
# artifacts with -DCHUDWARE_LTO=ON. Guarded by check_ipo_supported so an unsupported toolchain
# degrades to a warning instead of a hard configure error. Only meaningful in a Release build
# (where -O3/-DNDEBUG already apply); a no-op inliner across TU boundaries otherwise.
option(CHUDWARE_LTO "Enable interprocedural (link-time) optimization for release artifacts" OFF)
if(CHUDWARE_LTO)
  # CMP0069 NEW makes INTERPROCEDURAL_OPTIMIZATION actually take effect (else it's silently
  # ignored on targets whose effective policy is OLD); propagate the default to sub-projects.
  if(POLICY CMP0069)
    cmake_policy(SET CMP0069 NEW)
    set(CMAKE_POLICY_DEFAULT_CMP0069 NEW)
  endif()
  include(CheckIPOSupported)
  check_ipo_supported(RESULT _ipo_ok OUTPUT _ipo_msg LANGUAGES CXX)
  if(_ipo_ok)
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
    include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/MsvcLtoPool.cmake")
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
      # Keep machine code beside the LTO code in every object, bundled libraries
      # included, so the test programs can link without LTO (end of this file).
      add_compile_options(-ffat-lto-objects)
    endif()
    message(STATUS "CHUDWARE_LTO: interprocedural optimization ENABLED")
  else()
    message(WARNING "CHUDWARE_LTO requested but IPO unsupported by this toolchain: ${_ipo_msg}")
  endif()
endif()

# Split every Release object feeding the shared engine so the final ELF/Mach-O link can
# discard unreachable code and data. Developer configurations and unsupported platforms
# retain their existing compiler flags.
if((APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux") AND
   CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  add_compile_options(
    $<$<CONFIG:Release>:-ffunction-sections>
    $<$<CONFIG:Release>:-fdata-sections>)
endif()

# Wave 2: provision + link the OCCT 3D B-rep kernel. OFF keeps the fast solver
# build (Wave 1) self-contained; -DCHUDWARE_WITH_OCCT=ON auto-downloads OCCT and
# builds the geometry kernel + smoke test (see cmake/ProvisionOCCT.cmake).
option(CHUDWARE_WITH_OCCT "Provision + link the OCCT geometry kernel" OFF)

# MSVC: <windows.h> (pulled in transitively by OCCT headers) defines min()/max() macros that
# clobber std::min / std::max / std::numeric_limits<>::min, breaking e.g. core/api/libchudware.cpp.
# Suppress project-wide. Harmless without OCCT (windows.h isn't included then); mirrors the
# per-file `#define NOMINMAX` already present in a few sources.
# Also: MSVC only defines M_PI et al. in <cmath> under _USE_MATH_DEFINES; POSIX libcs always do,
# so tests written on Linux (test_mate, test_fea_contact, ...) used it freely. Project-wide.
if(MSVC)
  add_compile_definitions(NOMINMAX _USE_MATH_DEFINES)
endif()

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/PinnedGitSource.cmake")

# --- Eigen (header-only linear algebra; replaces numpy/scipy.linalg) ---------
# Eigen threads its matrix products only in files built with OpenMP, and here not all are. The linker
# keeps one version of each product, and the threaded caller then shares one scratch buffer between
# threads: results are wrong by 0.1 % without any error. So Eigen starts no threads anywhere,
# Polyhedral-FEA included. The solvers thread their own loops.
add_compile_definitions(EIGEN_DONT_PARALLELIZE)
# Primary tag identity: https://gitlab.com/api/v4/projects/libeigen%2Feigen/repository/tags/3.4.0
chudware_populate_pinned_git(eigen https://gitlab.com/libeigen/eigen.git
  3147391d946bb4b6c68edd901f2add6ac1f31f8c)
# Consume only the headers; upstream also configures unused BLAS/LAPACK and Fortran.
add_library(eigen INTERFACE)
target_include_directories(eigen INTERFACE "${eigen_SOURCE_DIR}")
add_library(Eigen3::Eigen ALIAS eigen)

# --- nlohmann/json (fixture / sketch dict parsing; same lib the host uses) ----
set(JSON_BuildTests OFF CACHE INTERNAL "")
# Primary commit: https://api.github.com/repos/nlohmann/json/commits/v3.11.3
chudware_populate_pinned_git(json https://github.com/nlohmann/json.git
  9cca280a4d0ccf0c08f47a99aa71d1b0e52f8d03)
add_subdirectory("${json_SOURCE_DIR}" "${json_BINARY_DIR}" EXCLUDE_FROM_ALL)

# --- miniz (ZIP read+write for the .step+ container) -------------------------
# Build the same 3.0.2 sources rather than the release's unauthenticated
# amalgamation. Primary commit: https://api.github.com/repos/richgel999/miniz/commits/3.0.2
chudware_populate_pinned_git(miniz https://github.com/richgel999/miniz.git
  293d4db1b7d0ffee9756d035b9ac6f7431ef8492)
add_library(chudware_miniz STATIC
  ${miniz_SOURCE_DIR}/miniz.c ${miniz_SOURCE_DIR}/miniz_zip.c
  ${miniz_SOURCE_DIR}/miniz_tinfl.c ${miniz_SOURCE_DIR}/miniz_tdef.c)
# Upstream's static build generates an empty export decoration.
# Preserve its timestamp on unchanged reconfigure: engine consumers include it.
file(MAKE_DIRECTORY "${miniz_BINARY_DIR}")
file(CONFIGURE OUTPUT "${miniz_BINARY_DIR}/miniz_export.h"
  CONTENT "#pragma once\n#define MINIZ_EXPORT\n" NEWLINE_STYLE LF)
target_include_directories(chudware_miniz PUBLIC "${miniz_SOURCE_DIR}" "${miniz_BINARY_DIR}")
# Match the dynamic CRT the rest of the core + the DLL use (silences LNK4098 and keeps
# miniz's malloc/free on the same heap as the DLL that calls mz_free).
set_property(TARGET chudware_miniz PROPERTY
  MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

# --- Spectra (header-only eigensolvers over Eigen; modal FEA shift-invert) ----
# Populate authenticated headers without running Spectra's upstream CMake.
# Primary commit: https://api.github.com/repos/yixuan/spectra/commits/v1.0.1
chudware_populate_pinned_git(spectra https://github.com/yixuan/spectra.git
  bdd707b9a872bb17622696ed3cca2a27b743a5b7)

# --- doctest (C++ unit tests; header-only) -----------------------------------
# Populate authenticated headers without running doctest's upstream CMake.
# Primary commit: https://api.github.com/repos/doctest/doctest/commits/v2.4.11
chudware_populate_pinned_git(doctest https://github.com/doctest/doctest.git
  ae7a13539fb71f270b87eb2e874fbac80bc8dda2)
# doctest adds 1 to the numbers it compares before it takes epsilon of them, so Approx(0.02).epsilon(0.1) also
# accepts 0.12. The tests use a copy where epsilon is a share of the numbers themselves, and absolute only at 0.
file(READ "${doctest_SOURCE_DIR}/doctest/doctest.h" _doctest)
string(REPLACE "m_scale(1.0)" "m_scale(value == 0.0 ? 1.0 : 0.0)" _strict "${_doctest}")
if(_strict STREQUAL _doctest)
  message(FATAL_ERROR "doctest.h no longer sets m_scale(1.0): check how Approx compares small numbers")
endif()
set(doctest_SOURCE_DIR "${CMAKE_BINARY_DIR}/strict-doctest")
file(GENERATE OUTPUT "${doctest_SOURCE_DIR}/doctest/doctest.h" CONTENT "${_strict}")

# Compile the doctest implementation once. Each test still links its own
# executable, and tests with custom entry points keep their own main.
add_library(chudware_doctest_main STATIC tests/doctest_main.cpp)
target_include_directories(chudware_doctest_main PUBLIC ${doctest_SOURCE_DIR})

# Only this small object should depend on the absolute checkout path. In
# particular, ccache can make __FILE__ relative to the build directory, which
# need not be the working directory when a test binary is run directly.
add_library(chudware_source_paths STATIC util/source_paths.cpp)
target_include_directories(chudware_source_paths PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
get_filename_component(_source_root "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
target_compile_definitions(chudware_source_paths PRIVATE CHUDWARE_SOURCE_DIR="${_source_root}")

# --- Clipper2 (polygon offset / boolean for the CAM toolpath engine) ----------
# Boost Software License 1.0 (GPL-clean, commercial-safe). The amalgamated lib
# ships its own CMakeLists under CPP/, but we POPULATE-only and compile the three
# engine .cpp ourselves into a tiny static lib (mirrors the miniz approach) to
# skip Clipper2's tests/benchmarks/USINGZ options. See contracts/licenses.md.
# Primary commit: https://api.github.com/repos/AngusJohnson/Clipper2/commits/Clipper2_1.5.4
chudware_populate_pinned_git(clipper2 https://github.com/AngusJohnson/Clipper2.git
  ef88ee97c0e759792e43a2b2d8072def6c9244e8)
add_library(chudware_clipper2 STATIC
  ${clipper2_SOURCE_DIR}/CPP/Clipper2Lib/src/clipper.engine.cpp
  ${clipper2_SOURCE_DIR}/CPP/Clipper2Lib/src/clipper.offset.cpp
  ${clipper2_SOURCE_DIR}/CPP/Clipper2Lib/src/clipper.rectclip.cpp)
target_include_directories(chudware_clipper2 PUBLIC
  ${clipper2_SOURCE_DIR}/CPP/Clipper2Lib/include)
set_property(TARGET chudware_clipper2 PROPERTY
  MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

# --- Boost headers (BSL-1.0): Polygon Voronoi for the CAM medial axis, Graph for OpenCAMLib ---
# One official release archive, SHA-256 pinned, reconstructed on every configure like the other
# managed SDKs. Only the header tree and the licence text are extracted; nothing is compiled.
# Primary upstream release asset digest:
# https://api.github.com/repos/boostorg/boost/releases/tags/boost-1.93.0
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/AuthenticatedArchive.cmake")
set(CHUDWARE_BOOST_VERSION "1.93.0")
if(NOT DEFINED BOOST_ARCHIVE_ROOT)
  set(BOOST_ARCHIVE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/boost"
      CACHE PATH "Where the pinned Boost release archive is cached")
endif()
set(_boost_tree "${CMAKE_BINARY_DIR}/authenticated-source/boost")
chudware_authenticated_archive(
  "https://github.com/boostorg/boost/releases/download/boost-${CHUDWARE_BOOST_VERSION}/boost-${CHUDWARE_BOOST_VERSION}-b2-nodocs.tar.xz"
  "${BOOST_ARCHIVE_ROOT}/boost-${CHUDWARE_BOOST_VERSION}-b2-nodocs.tar.xz"
  "1baff5ff15cf3a36b09711761b2487bab4ad8a32b752419e60ea0c99ee04320f"
  "${_boost_tree}"
  "boost-${CHUDWARE_BOOST_VERSION}/boost/*" "boost-${CHUDWARE_BOOST_VERSION}/LICENSE_1_0.txt")
add_library(chudware_boost_headers INTERFACE)
target_include_directories(chudware_boost_headers SYSTEM INTERFACE
  "${_boost_tree}/boost-${CHUDWARE_BOOST_VERSION}")
# Header-only use: never auto-link a compiled Boost library.
target_compile_definitions(chudware_boost_headers INTERFACE BOOST_ALL_NO_LIB)

# --- OpenCAMLib (LGPL-2.1-or-later): exact 3-axis drop-cutter and waterline for core/cam ----
# LGPL, so it is a SHARED library only (ocl.dll / libocl.so beside libchudware), built from the
# unmodified upstream sources of one pinned commit and replaceable by the user. Upstream's own
# CMake is not used: it builds docs, reads its version from git and defaults the C++ library
# OFF. core/cam/ocl_bridge.cpp is the only file that includes its headers. The WASM build has
# no shared libraries, so it keeps the sampled height-field path. See contracts/licenses.md.
# Primary commit: https://api.github.com/repos/aewallin/opencamlib/commits/1a450b7c3d3b669224a2a5d09aab7f319794574c
if(EMSCRIPTEN)
  set(_ocl_default OFF)
else()
  set(_ocl_default ON)
endif()
option(CHUDWARE_WITH_OCL "Back 3-axis CAM finishing with OpenCAMLib (shared library)" ${_ocl_default})
if(CHUDWARE_WITH_OCL)
  chudware_populate_pinned_git(opencamlib https://github.com/aewallin/opencamlib.git
    1a450b7c3d3b669224a2a5d09aab7f319794574c)
  set(_ocl_src "${opencamlib_SOURCE_DIR}/src")
  set(_ocl_dirs geo cutters algo dropcutter common)
  set(_ocl_sources "${_ocl_src}/ocl.cpp")
  foreach(_d ${_ocl_dirs})
    file(GLOB _s CONFIGURE_DEPENDS "${_ocl_src}/${_d}/*.cpp")
    list(APPEND _ocl_sources ${_s})
  endforeach()
  add_library(chudware_ocl SHARED ${_ocl_sources})
  # ocl.cpp includes the version header upstream generates from `git describe`.
  file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/generated/ocl")
  file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/generated/ocl/version_string.hpp"
    CONTENT "#pragma once\n#define VERSION_STRING \"1a450b7c3d3b\"\n" NEWLINE_STYLE LF)
  target_include_directories(chudware_ocl PRIVATE "${CMAKE_BINARY_DIR}/generated/ocl")
  set(_ocl_inc "${_ocl_src}")
  foreach(_d ${_ocl_dirs})
    list(APPEND _ocl_inc "${_ocl_src}/${_d}")
  endforeach()
  target_include_directories(chudware_ocl SYSTEM PUBLIC ${_ocl_inc})
  target_link_libraries(chudware_ocl PUBLIC chudware_boost_headers)
  find_package(OpenMP QUIET)
  if(OpenMP_CXX_FOUND)
    target_link_libraries(chudware_ocl PRIVATE OpenMP::OpenMP_CXX)
  endif()
  set_target_properties(chudware_ocl PROPERTIES
    OUTPUT_NAME ocl
    # C++17 like the rest of core: Boost.Graph is dropping C++14 (1.93 deprecates it).
    CXX_STANDARD 17
    WINDOWS_EXPORT_ALL_SYMBOLS ON
    # An export-all DLL must not be built from /GL objects (upstream does the same).
    INTERPROCEDURAL_OPTIMIZATION OFF
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL"
    # Beside libchudware and the test programs, which find it there ($ORIGIN on ELF).
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
  # Third-party code: build it as upstream wrote it, without our warning flags.
  if(MSVC)
    target_compile_options(chudware_ocl PRIVATE /w)
    # MSVC 19.52 (Visual Studio 2026) drops the inner loop of Weave::face_traverse when it
    # optimizes this file, so every waterline runs forever; 19.44 compiles it correctly. The
    # file only walks the finished graph: unoptimized, a waterline takes as long as before.
    if(MSVC_VERSION GREATER 1944)
      set_property(SOURCE "${_ocl_src}/algo/weave.cpp" APPEND PROPERTY COMPILE_OPTIONS /Od)
    endif()
  else()
    target_compile_options(chudware_ocl PRIVATE -w)
  endif()
endif()

# --- chudware_prof: in-process sampling profiler (Windows + Linux; no-op elsewhere) ----
# Windows: periodically suspends the registered modeling thread and walks its stack lock-free
# (RtlVirtualUnwind), symbolizing with DbgHelp at report time. Linux: a sampler thread signals
# the work thread, an async-signal-safe backtrace() feeds a ring, and dladdr/__cxa_demangle
# symbolize at report time. OCCT-free + tiny, so it links cleanly into libchudware.{dll,so} and the
# unit test. See core/prof/sampler.{h,cpp}.
add_library(chudware_prof STATIC
  prof/sampler.cpp
  prof/phases.cpp
  prof/tree.cpp)
target_include_directories(chudware_prof PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(chudware_prof PUBLIC nlohmann_json::nlohmann_json)
find_package(Threads REQUIRED)
if(WIN32)
  target_link_libraries(chudware_prof PUBLIC dbghelp)
else()
  # Linux/Unix: dladdr (symbolization) is in libdl on older glibc (CMAKE_DL_LIBS -> "dl" or "");
  # the sampler/drain run on a std::thread and the handler uses pthread_sigmask, so the POSIX
  # threads lib is required too. PUBLIC so both land on every consumer's final link line
  # (libchudware.so + test_prof).
  target_link_libraries(chudware_prof PUBLIC ${CMAKE_DL_LIBS} Threads::Threads)
endif()
set_property(TARGET chudware_prof PROPERTY
  MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

# --- libchudware solver ---------------------------------------------------------
add_library(chudware_solver STATIC
  solver/nsolve.cpp solver/row_space.cpp)
target_include_directories(chudware_solver PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(chudware_solver PUBLIC Eigen3::Eigen)

# --- libchudware geom (sketch-plane 2D<->3D lift + polar helpers) ---------------
add_library(chudware_geom STATIC
  geom/plane.cpp
  geom/airfoil.cpp)
target_include_directories(chudware_geom PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(chudware_geom PUBLIC Eigen3::Eigen)

# --- libchudware util (dimension-expression arithmetic evaluator + AICM handoff) -
# expr: the dimension-expression evaluator (the `evaluate` entry point) the sketch
# solver's resolve_dim() uses for expr:"A*B"-style dims.
# aicm_handoff: POSIX shm / Win named mapping for tess mesh.
# platform_paths / parent_death: the one spelling per OS of "where am I", "is that
# pid alive", and "bind this child's life to mine" — see util/platform_paths.h.
add_library(chudware_util STATIC
  doc/native_policy.cpp
  util/expr.cpp
  util/aicm_handoff.cpp
  util/resource_governor.cpp
  util/hardware_fault.cpp
  util/hardware_fault_posix.cpp
  util/thread_pool.cpp
  util/platform_paths.cpp
  util/managed_tools.cpp
  util/config_secrets.cpp
  util/parent_death.cpp
  util/subprocess.cpp
  security/integrity.cpp
  util/randombytes.cpp
  util/tweetnacl.c)
target_include_directories(chudware_util PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(chudware_util PUBLIC Threads::Threads nlohmann_json::nlohmann_json)
if(WIN32)
  target_link_libraries(chudware_util PUBLIC bcrypt crypt32)
elseif(APPLE)
  # randombytes.cpp draws from SecRandomCopyBytes.
  target_link_libraries(chudware_util PUBLIC "-framework Security")
elseif(UNIX)
  # shm_open/shm_unlink live in librt on older glibc; harmless empty on new glibc.
  target_link_libraries(chudware_util PUBLIC rt)
endif()

# --- libchudware sim (simulation solvers) ---------------------------------------
# FEA static linear elasticity first (tet4 + Eigen::SparseLU, ported from the retired
# Python engine); modal / LBM / SPICE follow. OCCT-free —
# pure Eigen — so it builds in the standalone config too. CUDA acceleration is a
# later layer on top of these correct CPU cores.
add_library(chudware_sim STATIC
  sim/fea_static.cpp
  sim/fea_composite.cpp
  sim/composite_mesh.cpp
  sim/supernodal_llt.cpp
  sim/two_level.cpp
  sim/block_modes.cpp
  sim/first_buckling.cpp
  sim/large_movement.cpp
  sim/mesh_matrix.cpp
  sim/fea_modal.cpp
  sim/directional_material.cpp
  sim/load_stiffness.cpp
  sim/spin_modes.cpp
  sim/fea_thermal.cpp
  sim/spice.cpp
  sim/numpy_rng.cpp
  sim/netlist.cpp
  sim/lbm.cpp
  sim/lbm_grid.cpp
  sim/lbm_rows.cpp
  sim/lbm_rows_avx2.cpp
  sim/tunnel_grid.cpp
  sim/tunnel_run.cpp
  sim/flow_run.cpp
  sim/pipe_flow.cpp
  sim/pipe_fv.cpp
  sim/sim_cache.cpp
  sim/sim_cancel.cpp
  sim/spice_sweep.cpp)
target_include_directories(chudware_sim PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_include_directories(chudware_sim PRIVATE ${spectra_SOURCE_DIR}/include)
# chudware_util: host resource_governor (memory admission/degrade). chudware_prof: the per-phase
# sim timers (prof/phases.h) every solver records into. PUBLIC so chudware_mesh (fea_run/mesher)
# and the final chudware DLL inherit both links.
target_link_libraries(chudware_sim PUBLIC Eigen3::Eigen nlohmann_json::nlohmann_json chudware_util chudware_prof
  PRIVATE chudware_materials)

# --- Optional CHOLMOD (SuiteSparse) supernodal Cholesky for the SPD FEA solve ------
# Eigen's SimplicialLDLT is scalar + single-threaded; on a bulky 3D solid its fill-in
# explodes (measured: 300s+, multi-GB RSS, one core pegged). CholmodSupernodalLLT runs
# BLAS3 kernels on dense supernodes over the threaded system BLAS -> 10-50x faster AND
# multithreaded. OPTIONAL: without SuiteSparse the FEA solvers lead with the in-tree
# supernodal LLT (sim/supernodal_llt.cpp, Eigen only), so no build is left on the scalar
# LDLT.
# OpenMP is linked so fea_static can cap the solver's thread count (leave cores for the GUI).
option(CHUDWARE_WITH_CHOLMOD "Use SuiteSparse CHOLMOD supernodal Cholesky for FEA (SPD)" ON)
if(CHUDWARE_WITH_CHOLMOD)
  find_path(CHOLMOD_INCLUDE_DIR cholmod.h PATH_SUFFIXES suitesparse)
  find_library(CHOLMOD_LIBRARY cholmod)
  find_library(SUITESPARSECONFIG_LIBRARY suitesparseconfig)
  if(CHOLMOD_INCLUDE_DIR AND CHOLMOD_LIBRARY)
    message(STATUS "chudware_sim: CHOLMOD supernodal FEA solver ENABLED (${CHOLMOD_LIBRARY})")
    target_compile_definitions(chudware_sim PRIVATE CHUDWARE_WITH_CHOLMOD)
    target_include_directories(chudware_sim PRIVATE ${CHOLMOD_INCLUDE_DIR})
    target_link_libraries(chudware_sim PUBLIC ${CHOLMOD_LIBRARY})
    if(SUITESPARSECONFIG_LIBRARY)
      target_link_libraries(chudware_sim PUBLIC ${SUITESPARSECONFIG_LIBRARY})
    endif()
  else()
    message(STATUS "chudware_sim: CHOLMOD not found — FEA uses the in-tree SupernodalLLT")
  endif()
endif()
find_package(OpenMP QUIET)
if(OpenMP_CXX_FOUND)
  target_link_libraries(chudware_sim PRIVATE OpenMP::OpenMP_CXX)
  target_compile_definitions(chudware_sim PRIVATE CHUDWARE_HAVE_OPENMP)
endif()

# The wind tunnel's inner loops, built for baseline and AVX2 machines and picked at run time.
# No fused multiply-add anywhere: every CPU and the GPU must give the same digits.
if(MSVC)
  set_source_files_properties(sim/lbm_rows_avx2.cpp PROPERTIES COMPILE_OPTIONS "/arch:AVX2;/fp:precise")
else()
  set_source_files_properties(sim/lbm_rows.cpp sim/lbm_rows_avx2.cpp sim/lbm_grid.cpp PROPERTIES
    COMPILE_OPTIONS "-ffp-contract=off;-Wno-psabi")
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$" AND NOT APPLE)
    set_property(SOURCE sim/lbm_rows_avx2.cpp APPEND PROPERTY COMPILE_OPTIONS "-mavx2")
  endif()
endif()

# --- Optional CUDA wind-tunnel backend -------------------------------------------
# Default OFF so CPU-only builds stay unchanged. When ON, finds CUDAToolkit under
# /usr/local if present and compiles sim/lbm_cuda.cu into chudware_sim.
option(CHUDWARE_WITH_CUDA "Build optional CUDA LBM backend (requires CUDAToolkit 13+)" OFF)
if(CHUDWARE_WITH_CUDA)
  file(GLOB _nvcc "/usr/local/cuda-13*/bin/nvcc")
  if(NOT DEFINED CMAKE_CUDA_COMPILER AND _nvcc)
    list(GET _nvcc -1 _nvcc)
    set(CMAKE_CUDA_COMPILER "${_nvcc}" CACHE FILEPATH "nvcc" FORCE)
  endif()
  enable_language(CUDA)
  find_package(CUDAToolkit REQUIRED)
  message(STATUS "chudware_sim: CUDA LBM backend ENABLED (${CUDAToolkit_VERSION})")
  target_sources(chudware_sim PRIVATE sim/lbm_cuda.cu)
  target_compile_definitions(chudware_sim PUBLIC CHUDWARE_WITH_CUDA)
  target_link_libraries(chudware_sim PUBLIC CUDA::cudart)
  set_target_properties(chudware_sim PROPERTIES
    CUDA_SEPARABLE_COMPILATION ON
    # Resolve here so downstream C++ targets cannot drop the Ampere image when
    # their default device-link architecture differs from this archive's list.
    CUDA_RESOLVE_DEVICE_SYMBOLS ON
    CUDA_ARCHITECTURES "75;86"
    CUDA_STANDARD 17)
  # sm_75 (Turing) + sm_86 (Ampere, RTX 3080 Ti). allow-unsupported-compiler is
  # needed when the host GCC is newer than nvcc's official support ceiling.
  target_compile_options(chudware_sim PRIVATE
    # CPU reference uses separately rounded float32 operations. Keep GPU fields
    # and derived force/continuity checks within the same numerical contract.
    $<$<COMPILE_LANGUAGE:CUDA>:--fmad=false>
    $<$<COMPILE_LANGUAGE:CUDA>:-allow-unsupported-compiler>)
endif()


# --- libchudware cam (computer-aided machining: toolpaths + post + sim) ----------
# The CAM suite: stock/tool/machine/op model, Clipper2-backed 2D geometry, the
# 2.5D/3D/turning/cutting toolpath generators, feeds & speeds, the data-driven
# post-processor (GRBL/LinuxCNC/Fanuc/Haas/Mach3/Marlin/Siemens/Centroid), the
# material-removal sim, and the stateful job session. OCCT-FREE — pure numerics +
# JSON like chudware_sim/chudware_ecad, so it builds in the standalone config and is
# unit-tested headless (test_cam). A separate OCCT extraction adapter (geom layer)
# feeds live-part geometry into operations for the product. See contracts/cam.md.
add_library(chudware_cam STATIC
  cam/auto_op.cpp
  cam/model.cpp
  cam/geometry.cpp
  cam/feeds.cpp
  cam/library.cpp
  cam/toolpath.cpp
  cam/operations.cpp
  cam/op_milling.cpp
  cam/op_drill.cpp
  cam/op_engrave.cpp
  cam/op_adaptive.cpp  cam/heightfield.cpp
  cam/medial_axis.cpp               # Boost.Polygon Voronoi: V-carve depth, adaptive entry
  cam/ocl_bridge.cpp                # OpenCAMLib drop-cutter/waterline (height field without it)
  cam/op_3d.cpp
  cam/op_cut.cpp
  cam/op_turn.cpp
  cam/op_multiaxis.cpp
  cam/kinematics.cpp
  cam/post.cpp
  cam/stock_sim.cpp
  cam/audit.cpp
  cam/session.cpp
  cam/sheet_metal.cpp               # flat blank -> cutting setup + press-brake plan
  cam/turn/process.cpp              # single-spindle XZ turning process model
  cam/turn/plan.cpp                 # turning geometry: profiles, insert reach, thread plan
  cam/cut/process.cpp               # laser / plasma / waterjet process profiles
  cam/cut/nest.cpp)                 # true-shape sheet nesting (Clipper2 no-fit polygons)
target_include_directories(chudware_cam PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(chudware_cam PUBLIC
  chudware_clipper2 chudware_miniz chudware_util nlohmann_json::nlohmann_json)
target_link_libraries(chudware_cam PRIVATE chudware_boost_headers)
if(CHUDWARE_WITH_OCL)
  target_link_libraries(chudware_cam PRIVATE chudware_ocl)
  target_compile_definitions(chudware_cam PRIVATE CHUDWARE_WITH_OCL)
endif()
# MSVC only defines M_PI et al. in <cmath> when _USE_MATH_DEFINES is set; the CAM math
# (helix/adaptive/stock-sim) relies on them. GCC/Clang expose them by default, so this is
# a no-op there. Target-scoped to avoid redefinition warnings in files that set it locally.
if(MSVC)
  # PUBLIC so consumers (e.g. test_cam) that use M_PI via the CAM headers get it too.
  target_compile_definitions(chudware_cam PUBLIC _USE_MATH_DEFINES)
endif()
set_property(TARGET chudware_cam PROPERTY
  MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

# --- libchudware ecad (ECAD document model: schema + ops + session) -------------
# KiCad file handling, agent operations and headless CLI bridge; OCCT-free.
add_library(chudware_ecad STATIC
  ecad/schema.cpp
  ecad/ops.cpp
  ecad/op_registry.cpp
  ecad/netlist.cpp
  ecad/erc.cpp
  ecad/drc.cpp
  ecad/autoroute.cpp
  ecad/hand_route.cpp
  ecad/dfm.cpp
  ecad/impedance.cpp
  ecad/zonefill.cpp
  ecad/library.cpp
  ecad/recipes.cpp
  ecad/symlib.cpp
  ecad/sync.cpp
  ecad/container.cpp
  ecad/kicad.cpp
  ecad/kicad_frame.cpp
  ecad/kicad_write.cpp
  ecad/kicad_libs.cpp
  ecad/kicad_cli.cpp
  ecad/session.cpp)
target_include_directories(chudware_ecad PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
# chudware_miniz is the ZIP read/write lib (shared with the .step+ container) — the
# .ecad+ container (container.cpp) writes/reads its archive through it.
# chudware_sim provides the SPICE circuit builder + MNA simulator that ecad_simulate
# (session.cpp) drives (schematic netlist -> SPICE circuit -> run). chudware_sim is
# pure-JSON and does NOT depend on chudware_ecad, so this introduces no cycle.
target_link_libraries(chudware_ecad PUBLIC nlohmann_json::nlohmann_json chudware_miniz chudware_sim
  chudware_util)  # util/subprocess.cpp (kicad-cli)
if(WIN32)
  target_link_libraries(chudware_ecad PUBLIC advapi32)
endif()

# mega-28 E28: autorouter min-clearance (pad/track spacing) — pure JSON, OCCT-free.
add_executable(test_autoroute tests/test_autoroute.cpp)
target_link_libraries(test_autoroute PRIVATE chudware_ecad chudware_source_paths chudware_doctest_main)
set_target_properties(test_autoroute PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME autoroute COMMAND test_autoroute)

# Firmware engine surface — project scaffold + pin-map +
# toolchain/build wrappers + probe-rs/esptool hardware path + co-verification +
# the Renode/QEMU emulator leg (fw_sim_run incl. §7 trace + §9 scenarios,
# fw_power_profile, fw_sensor_scenario) + the fw_* RPC dispatch
# (firmware/firmware_rpc.cpp). Pure JSON like chudware_sim/chudware_ecad; links
# chudware_ecad for session/netlist/schema/container resolution of board_doc_ref.
add_library(chudware_firmware STATIC
  firmware/subprocess.cpp
  firmware/templates_embedded.cpp
  firmware/mcu_pinouts.cpp
  firmware/pinmap.cpp
  firmware/project.cpp
  firmware/toolchains.cpp
  firmware/rp2.cpp
  firmware/hardware.cpp
  firmware/platform_db.cpp
  firmware/provision.cpp
  firmware/coverify.cpp
  firmware/eng_rails.cpp
  firmware/pyfmt.cpp
  firmware/scenario.cpp
  firmware/bus_models.cpp
  firmware/emulator.cpp
  firmware/powerprofile.cpp
  firmware/sensor_models.cpp
  firmware/sim_sensor_bridge.cpp
  firmware/firmware_rpc.cpp)
target_include_directories(chudware_firmware PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_include_directories(chudware_firmware PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated)
target_link_libraries(chudware_firmware PUBLIC nlohmann_json::nlohmann_json chudware_ecad)
if(WIN32)
  target_link_libraries(chudware_firmware PUBLIC advapi32)  # private_storage.h owner-only ACLs
endif()
if(MSVC)
  # MSVC only defines M_PI et al. in <cmath> when _USE_MATH_DEFINES is set (firmware/scenario.cpp).
  target_compile_definitions(chudware_firmware PUBLIC _USE_MATH_DEFINES)
endif()

add_executable(test_firmware tests/test_firmware.cpp)
target_link_libraries(test_firmware PRIVATE chudware_firmware chudware_source_paths chudware_doctest_main)
set_target_properties(test_firmware PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME firmware COMMAND test_firmware)
# RUN_SERIAL + a generous TIMEOUT. The live legs launch real renode/qemu processes whose
# cold start is CPU-bound; running them beside the CPU-heavy mesher suites starves their
# per-run deadline even though both pass independently — a machine-load artifact.
#
# Both halves were measured over 3 consecutive `ctest -j6` runs each:
#   90 s budgets only (no RUN_SERIAL) -> 1 of 3 runs still FAILED, ~178 s per run.
#   90 s budgets + RUN_SERIAL         -> 3 of 3 PASSED, ~268 s per run.
# So serialization is load-bearing, not belt-and-braces. The ~90 s of extra wall time
# buys a deterministic gate; a gate that fails a third of the time is worth nothing.
# Do not drop RUN_SERIAL without re-running that 3x comparison.
set_tests_properties(firmware PROPERTIES RUN_SERIAL TRUE TIMEOUT 600)

# util::run_process and firmware::run_capture; the test program is its own child.
add_executable(test_subprocess tests/test_subprocess.cpp)
target_include_directories(test_subprocess PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_subprocess PRIVATE chudware_firmware)
set_target_properties(test_subprocess PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME subprocess COMMAND test_subprocess)

# fw_cli: manual debugging CLI — reads {"method","params"} and prints the
# firmware::call result as one JSON line. Built for hand diagnosis; no test or
# script drives it (its Python parity harness is retired).
add_executable(fw_cli firmware/fw_cli.cpp)
target_link_libraries(fw_cli PRIVATE chudware_firmware)
set_target_properties(fw_cli PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

# KiCad importers (import_kicad_sch / import_kicad_pcb) + the ecad_open
# .kicad_* extension dispatch (cases carried over from the retired Python engine).
add_executable(test_kicad_import tests/test_kicad_import.cpp)
target_include_directories(test_kicad_import PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_kicad_import PRIVATE chudware_ecad)
set_target_properties(test_kicad_import PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME kicad_import COMMAND test_kicad_import)

add_executable(test_kicad_roundtrip tests/test_kicad_roundtrip.cpp)
target_link_libraries(test_kicad_roundtrip PRIVATE chudware_ecad chudware_source_paths chudware_doctest_main)
set_target_properties(test_kicad_roundtrip PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME kicad_roundtrip COMMAND test_kicad_roundtrip)

add_executable(test_kicad_libs tests/test_kicad_libs.cpp)
target_include_directories(test_kicad_libs PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_kicad_libs PRIVATE chudware_ecad)
set_target_properties(test_kicad_libs PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME kicad_libs COMMAND test_kicad_libs)

add_executable(test_kicad_cli tests/test_kicad_cli.cpp)
target_include_directories(test_kicad_cli PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_kicad_cli PRIVATE chudware_ecad)
set_target_properties(test_kicad_cli PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME kicad_cli COMMAND test_kicad_cli)

# Schematic engine contract tests — sheet-scoped connectivity, segment attachment,
# label scoping, buses, multi-unit grouping, the corrected ERC drive/power/no-connect
# semantics, the native symbol library, the op vocabulary, KiCad save safety,
# ecad_design's recipe compiler, resolve_pick and describe. Each case pins a defect
# that shipped before the 2026-08 overhaul; see the header of the file.
add_executable(test_sch_engine tests/test_sch_engine.cpp)
target_include_directories(test_sch_engine PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_sch_engine PRIVATE chudware_ecad)
set_target_properties(test_sch_engine PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME sch_engine COMMAND test_sch_engine)

# PCB DRC geometry — the copper model's input coverage, not its rule ordering.
# Arc-kind tracks were dropped by track_shape(), so they were invisible to DRC,
# to the autorouter's obstacle map and to zone-fill's keepout carve (all three
# read copper_shapes()) — the router could lay a track across an arc of another
# net and a pour could flood it, creating a short DRC then could not see. Zone
# copper was absent from the DRC model entirely, so a pour left stale by a moved
# footprint went unreported. Net classes were honored for clearance but not for
# track width or via size, so a track thinner than its own class's minimum
# passed. Each case here fails against the pre-fix engine.
add_executable(test_drc_geometry tests/test_drc_geometry.cpp)
target_include_directories(test_drc_geometry PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_drc_geometry PRIVATE chudware_ecad)
set_target_properties(test_drc_geometry PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME drc_geometry COMMAND test_drc_geometry)

# Structural engine surface — aicad.structure/1 document model,
# the direct-stiffness 3D frame solver (PyNite-equivalent subset: global-
# direction point/distributed member loads, fully-fixed supports, ASCE 7
# combos, beam-segmentation member-force/deflection extraction), the AISC +
# lumber section libraries (embedded curated tables), the member
# failure screen, the ENR-rate cost takeoff, and the struct_* RPC dispatch
# (structural/structural_rpc.cpp). Pure Eigen + JSON like chudware_sim; OCCT-free.
add_library(chudware_structural STATIC
  structural/model.cpp
  structural/solver.cpp
  structural/sections.cpp
  structural/checks.cpp
  structural/steel.cpp
  structural/wood.cpp
  structural/estimate.cpp
  structural/structural_rpc.cpp)
target_include_directories(chudware_structural PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(chudware_structural PUBLIC Eigen3::Eigen nlohmann_json::nlohmann_json)

add_executable(test_structural tests/test_structural.cpp)
target_link_libraries(test_structural PRIVATE chudware_structural chudware_source_paths chudware_doctest_main)
set_target_properties(test_structural PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME structural COMMAND test_structural)

# struct_cli: manual debugging CLI — reads {"method","params"} and prints the
# structural::call result as one JSON line. No test or script drives it (its
# PyNite parity harness is retired).
add_executable(struct_cli structural/struct_cli.cpp)
target_link_libraries(struct_cli PRIVATE chudware_structural)
set_target_properties(struct_cli PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

enable_testing()

add_executable(test_wind_tunnel tests/test_wind_tunnel.cpp)
target_link_libraries(test_wind_tunnel PRIVATE chudware_sim chudware_doctest_main)
set_target_properties(test_wind_tunnel PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME wind_tunnel COMMAND test_wind_tunnel)

add_executable(test_sim tests/test_sim.cpp)
target_include_directories(test_sim PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_sim PRIVATE chudware_sim)
target_link_libraries(test_sim PRIVATE chudware_piping)
set_target_properties(test_sim PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME sim COMMAND test_sim)

# Second-order (tet10) quadratic-tet FEA gate: node-ordering sanity + axial accuracy
# + cantilever bending (tet10 relieves tet4 shear-locking). OCCT-/gmsh-free (inline
# structured box meshes), so it links only chudware_sim like test_sim.
add_executable(test_modal tests/test_modal.cpp)
target_include_directories(test_modal PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_modal PRIVATE chudware_sim)
set_target_properties(test_modal PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME modal COMMAND test_modal)

add_executable(test_tet10 tests/test_tet10.cpp)
target_include_directories(test_tet10 PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_tet10 PRIVATE chudware_sim)
set_target_properties(test_tet10 PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME tet10 COMMAND test_tet10)

# Exact-solution verification of the FEA kernels (patch tests, manufactured solutions,
# observed order of accuracy). See docs/simulation/SOLVER_VERIFICATION.md.
add_executable(test_fea_verification tests/test_fea_verification.cpp)
target_include_directories(test_fea_verification PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_fea_verification PRIVATE chudware_sim)
set_target_properties(test_fea_verification PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
# The friction cases run beside the others: together they come near the release legs' time limit.
add_test(NAME fea_verification COMMAND test_fea_verification "--test-case-exclude=friction:*")
add_test(NAME fea_friction COMMAND test_fea_verification "--test-case=friction:*")

# In-tree supernodal Cholesky (the FEA solver ladder's lead rung without SuiteSparse),
# checked against Eigen's SimplicialLDLT on finite-element patterns.
add_executable(test_supernodal_llt tests/test_supernodal_llt.cpp)
target_include_directories(test_supernodal_llt PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_supernodal_llt PRIVATE chudware_sim $<$<BOOL:${OpenMP_CXX_FOUND}>:OpenMP::OpenMP_CXX>)
set_target_properties(test_supernodal_llt PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
if(CHUDWARE_WITH_CHOLMOD AND CHOLMOD_INCLUDE_DIR AND CHOLMOD_LIBRARY)
  target_compile_definitions(test_supernodal_llt PRIVATE CHUDWARE_WITH_CHOLMOD)
  target_include_directories(test_supernodal_llt PRIVATE ${CHOLMOD_INCLUDE_DIR})
endif()
add_test(NAME supernodal_llt COMMAND test_supernodal_llt)

# Steady-state thermal (heat-conduction) FEA gate — validates the conduction
# kernel against the closed-form 1D plane-wall (Dirichlet) and wall+convection (Robin)
# solutions, on tet4 and tet10. OCCT-/mesher-free (inline structured box meshes), so it
# links only chudware_sim like test_sim / test_modal.
add_executable(test_thermal tests/test_thermal.cpp)
target_include_directories(test_thermal PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_thermal PRIVATE chudware_sim)
set_target_properties(test_thermal PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME thermal COMMAND test_thermal)

# SPICE deck parser + schematic->circuit mapper (parse_netlist / netlist_to_spice_circuit,
# incl. the starter SYMBOL libid fallback via symbol_sim_table). OCCT-free, links chudware_sim.
add_executable(test_spice_netlist
  tests/test_spice_netlist.cpp)
target_include_directories(test_spice_netlist PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_spice_netlist PRIVATE chudware_sim)
set_target_properties(test_spice_netlist PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME spice_netlist COMMAND test_spice_netlist)

# --- batched parallel SPICE sweep (governed thread pool, OCCT-free) ----------
add_executable(test_spice_sweep
  tests/test_spice_sweep.cpp)
target_include_directories(test_spice_sweep PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_spice_sweep PRIVATE chudware_sim)
set_target_properties(test_spice_sweep PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME spice_sweep COMMAND test_spice_sweep)

# CAM suite tests: model serialization round-trips, Clipper2 geometry (offset /
# boolean / pocket clearing / raster), feeds & speeds, the toolpath generators,
# the post-processor dialects, and the material-removal sim. OCCT-free; links
# chudware_cam (which pulls in Clipper2 + miniz). Grows with each CAM wave.
add_executable(test_cam
  tests/test_cam.cpp
  tests/test_cam_library.cpp
  tests/test_cam_machines.cpp
  tests/test_cam_ocl.cpp
  tests/test_cam_editors.cpp
  tests/test_cam_auto_op.cpp)
target_link_libraries(test_cam PRIVATE chudware_cam chudware_source_paths chudware_doctest_main)
set_target_properties(test_cam PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME cam COMMAND test_cam)

# --- libchudware sketch (parameterization + constraints over the solver core) ---
add_library(chudware_sketch STATIC
  sketch/sketch.cpp
  sketch/sketch3d.cpp
  sketch/sketch_define.cpp)
target_include_directories(chudware_sketch PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(chudware_sketch PUBLIC chudware_solver chudware_util nlohmann_json::nlohmann_json)

# --- sketch_cli (native sketch-solve driver; testdata/corpora/sw_parity/_run_fixtures.py) ---
# Reads { "sketch":{...}, "env":{...} } from argv[1] (or stdin if "-") and prints
# the solve_sketch result as one JSON line. Output to bin/ alongside the tests.
add_executable(sketch_cli
  sketch/sketch_cli.cpp)
target_link_libraries(sketch_cli PRIVATE chudware_sketch)
set_target_properties(sketch_cli PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

# --- tests -------------------------------------------------------------------
add_executable(test_nsolve
  tests/test_nsolve.cpp)
target_include_directories(test_nsolve PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_nsolve PRIVATE chudware_solver)
set_target_properties(test_nsolve PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME nsolve COMMAND test_nsolve)

# --- sampling profiler unit test (OCCT-free) ---------------------------------
# Windows: ships a PDB (/Z7 /DEBUG) so the hot function resolves by name. Linux: exports its
# symbols (-rdynamic) so dladdr can name frames. Either way it exercises the stack walk +
# symbolization end to end.
add_executable(test_prof
  tests/test_prof.cpp)
target_include_directories(test_prof PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_prof PRIVATE chudware_prof)
set_target_properties(test_prof PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
if(MSVC)
  target_compile_options(test_prof PRIVATE /Z7)
  target_link_options(test_prof PRIVATE /DEBUG /OPT:REF /OPT:ICF)
elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  # Export the executable's symbols into the dynamic symbol table so dladdr() (Linux
  # symbolization) can name our frames in the report.
  target_link_options(test_prof PRIVATE -rdynamic)
endif()
add_test(NAME prof COMMAND test_prof)

# --- per-phase sim timer unit test (OCCT-free) --------------------------------
# Exercises prof/phases.{h,cpp} directly (StudyScope/PhaseScope/add/report) AND proves the
# fea_static solver records its solve.* phases end to end (chudware_sim is OCCT-free).
add_executable(test_prof_phases
  tests/test_prof_phases.cpp)
target_include_directories(test_prof_phases PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_prof_phases PRIVATE chudware_prof chudware_sim)
set_target_properties(test_prof_phases PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME prof_phases COMMAND test_prof_phases)

# --- nested call-tree / phase-tree profiler unit test (OCCT-free) ------------
add_executable(test_prof_tree
  tests/test_prof_tree.cpp)
target_include_directories(test_prof_tree PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_prof_tree PRIVATE chudware_prof)
set_target_properties(test_prof_tree PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME prof_tree COMMAND test_prof_tree)

add_executable(test_sketch
  tests/test_sketch.cpp)
target_include_directories(test_sketch PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_sketch PRIVATE chudware_sketch)
set_target_properties(test_sketch PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME sketch COMMAND test_sketch)

add_executable(test_sketch3d
  tests/test_sketch3d.cpp)
target_include_directories(test_sketch3d PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_sketch3d PRIVATE chudware_sketch)
set_target_properties(test_sketch3d PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME sketch3d COMMAND test_sketch3d)

add_executable(test_sketch_define
  tests/test_sketch_define.cpp)
target_include_directories(test_sketch_define PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_sketch_define PRIVATE chudware_sketch)
set_target_properties(test_sketch_define PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME sketch_define COMMAND test_sketch_define)

add_executable(test_drag
  tests/test_drag.cpp)
target_include_directories(test_drag PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_drag PRIVATE chudware_sketch)
set_target_properties(test_drag PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME drag COMMAND test_drag)

add_executable(test_freecad_parity
  tests/test_freecad_parity.cpp)
target_include_directories(test_freecad_parity PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_freecad_parity PRIVATE chudware_sketch)
set_target_properties(test_freecad_parity PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME freecad_parity COMMAND test_freecad_parity)

add_executable(test_plane
  tests/test_plane.cpp)
target_include_directories(test_plane PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_plane PRIVATE chudware_geom)
set_target_properties(test_plane PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME plane COMMAND test_plane)

add_executable(test_managed_tools tests/test_managed_tools.cpp)
target_include_directories(test_managed_tools PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_managed_tools PRIVATE chudware_util)
set_target_properties(test_managed_tools PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME managed_tools COMMAND test_managed_tools)

add_executable(test_expr
  tests/test_expr.cpp)
target_include_directories(test_expr PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_expr PRIVATE chudware_util)
set_target_properties(test_expr PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME expr COMMAND test_expr)

add_executable(test_governor
  tests/test_governor.cpp)
target_include_directories(test_governor PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_governor PRIVATE chudware_util)
set_target_properties(test_governor PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME governor COMMAND test_governor)

# --- shared thread-pool unit test (governed concurrency, OCCT-free) ----------
add_executable(test_thread_pool
  tests/test_thread_pool.cpp)
target_include_directories(test_thread_pool PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_thread_pool PRIVATE chudware_util)
set_target_properties(test_thread_pool PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME thread_pool COMMAND test_thread_pool)

# --- libchudware geom-aicm (OCCT-free AICM v1 writer) ---------------------------
# The encoder half of the AICM v1 contract (contracts/mesh_format.md), kept OCCT-free so it builds and
# unit-tests in the default (CHUDWARE_WITH_OCCT=OFF) configuration too. The OCCT
# tessellator below links this same lib.
add_library(chudware_aicm STATIC
  geom/aicm.cpp)
target_include_directories(chudware_aicm PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

# --- libchudware agent (LLM provider layer; WinHTTP TLS, OCCT-free) -------------
# P51: C++ port of services/agent/providers/*.py — the request builders + response parsers
# for Anthropic / OpenAI-compatible / llama.cpp / mock providers, plus a native
# WinHTTP POST (no libcurl/OpenSSL), subscription-auth refresh, provider resolution
# (offline/ITAR guard), and the in-app Ask / PropertyManager-assist single-call helpers.
# Top-level (NOT inside if(CHUDWARE_WITH_OCCT)) so it builds in both configs. Dynamic
# CRT to match chudware_miniz / the DLL heap.
add_library(chudware_agent STATIC
  agent/http.cpp
  agent/auth.cpp
  agent/providers.cpp
  agent/paths.cpp
  agent/config.cpp
  agent/ask.cpp
  agent/pm_assist.cpp)
target_include_directories(chudware_agent PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(chudware_agent PUBLIC chudware_util nlohmann_json::nlohmann_json)
if(WIN32)
  target_link_libraries(chudware_agent PUBLIC winhttp bcrypt ws2_32)
else()
  # POSIX HTTP backend (agent/http.cpp #else branch): libcurl over the system TLS/CA store.
  find_package(CURL REQUIRED)
  target_link_libraries(chudware_agent PUBLIC CURL::libcurl)
endif()
set_property(TARGET chudware_agent PROPERTY
  MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

# Provider request builders/parsers, provider resolution and redaction (agent/providers.cpp,
# agent/config.cpp). OCCT-free, links chudware_agent.
add_executable(test_agent
  tests/test_agent.cpp)
target_include_directories(test_agent PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_agent PRIVATE chudware_agent)
set_target_properties(test_agent PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME agent COMMAND test_agent)

# subscription-auth store + pre-run refresh (agent/auth.cpp). OCCT-free, links
# chudware_agent; all cases run against a scratch XDG config dir with a fake HTTP seam.
add_executable(test_agent_auth
  tests/test_agent_auth.cpp)
target_include_directories(test_agent_auth PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_agent_auth PRIVATE chudware_agent)
set_target_properties(test_agent_auth PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME agent_auth COMMAND test_agent_auth)

# The blocking HTTP client (agent/http.cpp), against a listener the test starts itself on the
# loopback interface: no outside network.
add_executable(test_agent_http
  tests/test_agent_http.cpp)
target_include_directories(test_agent_http PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_agent_http PRIVATE chudware_agent)
set_target_properties(test_agent_http PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME agent_http COMMAND test_agent_http)

# Non-ASCII file and user-folder names through code that takes plain-string paths.
add_executable(test_unicode_paths
  tests/test_unicode_paths.cpp)
target_include_directories(test_unicode_paths PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_unicode_paths PRIVATE chudware_agent chudware_aicm)
if(WIN32)
  target_sources(test_unicode_paths PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../services/ipc/ipc_discovery_win.cpp)
  target_link_libraries(test_unicode_paths PRIVATE advapi32)
endif()
set_target_properties(test_unicode_paths PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME unicode_paths COMMAND test_unicode_paths)

# Credentials in config.json (util/config_secrets.cpp). The same binary reveals or seals a
# file for services/agent/test_config_secrets.py, which checks the Python twin against it.
add_executable(test_config_secrets
  tests/test_config_secrets.cpp)
target_include_directories(test_config_secrets PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_config_secrets PRIVATE chudware_agent chudware_sourcing)
set_target_properties(test_config_secrets PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME config_secrets COMMAND test_config_secrets)

# --- host AICM loader for core round-trip tests --------------------------------
# The GUI's own reader (host/src/render/aicm_loader.cpp, the one host/CMakeLists.txt
# ships), compiled once and linked into every core test that parses write_aicm output,
# so those tests prove byte compatibility with the parser users actually run. Its only
# engine dependency is util/aicm_handoff (chudware_util). The include root is the
# loader's OWN directory, NOT host/src — the latter contains a project-local math.h
# that shadows the CRT <math.h> and breaks <cmath>/<cstdlib> (MSVC C2039 'sinhf').
add_library(chudware_host_aicm_loader STATIC
  ${CMAKE_CURRENT_SOURCE_DIR}/../host/src/render/aicm_loader.cpp)
target_include_directories(chudware_host_aicm_loader PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/../host/src/render)
target_link_libraries(chudware_host_aicm_loader PUBLIC chudware_util)

add_executable(test_aicm
  tests/test_aicm_writer.cpp)
target_include_directories(test_aicm PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_aicm PRIVATE chudware_aicm chudware_host_aicm_loader)
set_target_properties(test_aicm PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME aicm COMMAND test_aicm)

# --- libchudware parts (parametric standard-parts catalog) ----------------------
# Generates EDITABLE geometry for off-the-shelf hardware (fasteners/nuts/washers/
# standoffs/bearings/inserts/dowels) by EMITTING document ops — so it is OCCT-free
# (only JSON; the doc engine compiles the geometry). The numbers mirror
# services/agent/prompts/shared/cheatsheets/hardware.md. Linked into the libchudware DLL below
# (parts_make / parts_catalog_list RPCs) and unit-tested in both configs.
# parts/place.cpp (C++ port of place.py) is the part_place / part_import_file
# placement router: the symbol_footprint leg drives chudware_ecad's apply_ops and
# the fitting_id / fmu_component legs use the chudware_piping / chudware_hydraulic
# schema factories — all still pure JSON / OCCT-free (the doc-creating RPCs and
# the PartRecord hub lookup stay Seams injections wired in libchudware.cpp).
add_library(chudware_parts STATIC
  parts/catalog.cpp
  parts/generate.cpp
  parts/fitting_geometry.cpp
  parts/section_geometry.cpp
  parts/place.cpp)
target_include_directories(chudware_parts PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(chudware_parts PUBLIC
  nlohmann_json::nlohmann_json chudware_ecad chudware_hydraulic chudware_structural)

add_executable(test_parts tests/test_parts.cpp)
target_include_directories(test_parts PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_parts PRIVATE chudware_parts)
set_target_properties(test_parts PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME parts COMMAND test_parts)

add_executable(test_parts_place tests/test_parts_place.cpp)
target_include_directories(test_parts_place PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_parts_place PRIVATE chudware_parts)
set_target_properties(test_parts_place PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME parts_place COMMAND test_parts_place)

add_executable(test_parts_geometry tests/test_parts_geometry.cpp)
target_include_directories(test_parts_geometry PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_parts_geometry PRIVATE chudware_parts)
set_target_properties(test_parts_geometry PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME parts_geometry COMMAND test_parts_geometry)

# --- libchudware sourcing (BOM roll-up / cost model / spec-match / providers) -------
# C++ port of the retired Python {bom,cost_model,spec_sheet_matcher,parts_providers,
# quote_providers}.py backing the worker methods bom_rollup / bom_price /
# request_quote / match_part_number / vendor_part_fetch and the MCP spec_sheet_match
# lane. PURE (OCCT-free, no doc/ecad/agent linkage): every side effect — assembly /
# board loading, HTTP transport, model building — is a Seams injection point, so the
# libchudware dispatch glue supplies the production defaults and tests run fully
# offline. Linked into the libchudware DLL below and unit-tested in both configs.
add_library(chudware_sourcing STATIC
  sourcing/bom.cpp
  sourcing/config.cpp
  sourcing/cost.cpp
  sourcing/providers.cpp
  sourcing/quote.cpp
  sourcing/sourcing.cpp
  sourcing/specmatch.cpp
  sourcing/vendorreg.cpp)
target_include_directories(chudware_sourcing PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(chudware_sourcing PUBLIC chudware_util nlohmann_json::nlohmann_json)

add_executable(test_sourcing tests/test_sourcing.cpp)
target_include_directories(test_sourcing PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_sourcing PRIVATE chudware_sourcing)
set_target_properties(test_sourcing PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME sourcing COMMAND test_sourcing)

# --- libchudware tolerance / mechanical / materials / dfm ---------------------------
# C++ ports of the retired Python {tolerance/stackup, mechanical/{gear_check,bearing_life},
# materials/registry, dfm/process_profiles} modules behind
# the MCP stackup_analyze / gear_check / bearing_life tools, the CAM materials seam,
# the FEA material library and the intake/dimension-scheme DfM brain. PURE (OCCT-free,
# no doc/ecad/agent linkage); each owns its methods behind a single
# call(method, params, result, err) dispatch entry for the libchudware glue. Envelope
# parity with those retired modules is pinned by frozen golden fixtures under tests/data/
# (captured before their deletion — see each test's header comment).
add_library(chudware_tolerance STATIC
  tolerance/stackup.cpp)
target_include_directories(chudware_tolerance PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(chudware_tolerance PUBLIC nlohmann_json::nlohmann_json)

add_library(chudware_mechanical STATIC
  mechanical/mechanical.cpp
  mechanical/composite.cpp
  mechanical/design_calc.cpp
  mechanical/fasteners.cpp
  mechanical/machine_elements.cpp
  mechanical/welds.cpp)
target_include_directories(chudware_mechanical PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(chudware_mechanical PUBLIC nlohmann_json::nlohmann_json PRIVATE Eigen3::Eigen chudware_materials)

add_library(chudware_materials STATIC
  materials/materials.cpp)
target_include_directories(chudware_materials PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(chudware_materials PUBLIC nlohmann_json::nlohmann_json)
target_link_libraries(chudware_materials PRIVATE chudware_source_paths)
target_link_libraries(chudware_cam PRIVATE chudware_source_paths)

add_library(chudware_dfm STATIC
  dfm/process_profiles.cpp)
target_include_directories(chudware_dfm PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(chudware_dfm PUBLIC chudware_materials nlohmann_json::nlohmann_json)

add_executable(test_tolerance tests/test_tolerance.cpp)
target_link_libraries(test_tolerance PRIVATE chudware_tolerance chudware_source_paths chudware_doctest_main)
set_target_properties(test_tolerance PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME tolerance COMMAND test_tolerance)

add_executable(test_mechanical tests/test_mechanical.cpp tests/test_composite.cpp tests/test_design_calc.cpp)
target_link_libraries(test_mechanical PRIVATE chudware_mechanical chudware_source_paths chudware_doctest_main)
set_target_properties(test_mechanical PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME mechanical COMMAND test_mechanical)
set_tests_properties(mechanical PROPERTIES
  ENVIRONMENT "CHUDWARE_MATERIALS_REGISTRY=${CMAKE_CURRENT_SOURCE_DIR}/data/materials/registry.json")

add_executable(test_materials tests/test_materials.cpp)
target_include_directories(test_materials PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_materials PRIVATE chudware_materials chudware_source_paths)
set_target_properties(test_materials PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME materials COMMAND test_materials)

add_executable(test_dfm tests/test_dfm.cpp)
target_include_directories(test_dfm PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_dfm PRIVATE chudware_dfm chudware_source_paths)
set_target_properties(test_dfm PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME dfm COMMAND test_dfm)

# --- libchudware piping + hydraulic ----------------------------------------------
# C++ ports of the retired Python piping modules (1-D liquid + gas network solver, fluid
# properties, B36 schedule catalog, CFD handoff math) and
# hydraulic modules (ISO 1219 circuit schema, cylinder/pump/accumulator/
# valve sizing, BOM) plus the services/mcp tool envelopes for both families
# (incl. the aicad.simhandoff/1 builders they share). PURE (OCCT-free, no
# doc/ecad/agent linkage): the `fluids` algorithms those modules called (Clamond
# friction factor, Rennels fitting K) are re-implemented and the B36.10M/19M
# schedule tables + B16 fitting CSV are vendored (pipe_tables.h, generated
# from the MIT fluids package; fittings_data.h), so the port always behaves
# like a fluids-present box. Each family owns its methods behind a single
# call(method, params, result) dispatch entry for the libchudware glue.
add_library(chudware_piping STATIC
  piping/bom.cpp
  piping/catalog.cpp
  piping/cfd.cpp
  piping/duct.cpp
  piping/fluid_properties.cpp
  piping/piping.cpp
  piping/route.cpp
  piping/edit.cpp
  piping/schema.cpp
  piping/simhandoff.cpp
  piping/solve.cpp
  piping/spec.cpp
  piping/vessel.cpp)
target_include_directories(chudware_piping PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(chudware_piping PUBLIC nlohmann_json::nlohmann_json chudware_util)
if(MSVC)
  # MSVC only defines M_PI et al. in <cmath> when _USE_MATH_DEFINES is set.
  target_compile_definitions(chudware_piping PUBLIC _USE_MATH_DEFINES)
endif()

add_library(chudware_hydraulic STATIC
  hydraulic/bom.cpp
  hydraulic/handoff.cpp
  hydraulic/hydraulic.cpp
  hydraulic/motor.cpp
  hydraulic/schema.cpp
  hydraulic/sim.cpp
  hydraulic/templates.cpp
  hydraulic/solve.cpp)
target_include_directories(chudware_hydraulic PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(chudware_hydraulic PUBLIC chudware_piping nlohmann_json::nlohmann_json)
if(MSVC)
  target_compile_definitions(chudware_hydraulic PUBLIC _USE_MATH_DEFINES)
endif()

add_library(chudware_harness STATIC
  harness/geometry.cpp
  harness/obstacles.cpp
  harness/route.cpp
  harness/path_check.cpp)
target_include_directories(chudware_harness PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(chudware_harness PUBLIC nlohmann_json::nlohmann_json)

add_executable(test_harness_route tests/test_harness_route.cpp)
target_include_directories(test_harness_route PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_harness_route PRIVATE chudware_harness)
set_target_properties(test_harness_route PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME harness_route COMMAND test_harness_route)

add_executable(test_piping tests/test_piping.cpp)
target_include_directories(test_piping PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_piping PRIVATE chudware_piping)
set_target_properties(test_piping PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME piping COMMAND test_piping)

# Industrial process sizing (ASME VIII-1 vessels, equal-friction duct systems).
add_executable(test_industrial tests/test_industrial.cpp)
target_include_directories(test_industrial PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_industrial PRIVATE chudware_piping)
set_target_properties(test_industrial PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME industrial COMMAND test_industrial)

add_executable(test_hydraulic tests/test_hydraulic.cpp)
target_include_directories(test_hydraulic PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_hydraulic PRIVATE chudware_hydraulic)
set_target_properties(test_hydraulic PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME hydraulic COMMAND test_hydraulic)

# rpc_cli: manual debugging CLI — {"method","params"} per line on stdin -> dispatch
# result per line. No test or script drives it (its parity harness is retired).
add_executable(rpc_cli piping/rpc_cli.cpp)
target_link_libraries(rpc_cli PRIVATE chudware_hydraulic chudware_piping)
set_target_properties(rpc_cli PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

# --- Wave 2: OCCT geometry kernel (opt-in) -----------------------------------
if(CHUDWARE_WITH_OCCT)
  include(ProvisionOCCT)

  # Engraved text is geometry. Keep the same typefaces beside the engine and
  # its tests even when the build tree is outside the source checkout.
  # The container builds the kernel before adding the assets tree to the
  # runtime image. When the tree is present, require every bundled font.
  if((WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "Linux") AND
     IS_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/../assets")
    set(_font_bins "${CMAKE_BINARY_DIR}/bin")
    if(CMAKE_CONFIGURATION_TYPES)
      list(TRANSFORM CMAKE_CONFIGURATION_TYPES PREPEND "${CMAKE_BINARY_DIR}/bin/"
           OUTPUT_VARIABLE _font_bins)
    endif()
    foreach(_bin IN LISTS _font_bins)
      foreach(_font IN ITEMS Rubik-Regular.ttf Rubik-Medium.ttf Rubik-Bold.ttf
                             JetBrainsMono-Regular.ttf OFL.txt)
        configure_file("${CMAKE_CURRENT_SOURCE_DIR}/../assets/fonts/${_font}"
                       "${_bin}/assets/fonts/${_font}" COPYONLY)
      endforeach()
    endforeach()
  endif()

  # --- Optional third-party sub-dependencies ---------------------------------
  file(GLOB _have_lib3mf
       "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/lib3mf/*/lib/lib3mf.so"
       "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/lib3mf/*/lib/lib3mf.lib")
  file(GLOB _have_opennurbs
       "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/opennurbs/*/lib/*opennurbs*")

  # One-time migration of pre-rebrand caches for the remaining optional format
  # dependencies. Netgen is gone; clear both historical cache spellings so they
  # cannot silently influence a later configure.
  foreach(_f LIB3MF OPENNURBS)
    if(DEFINED AICAD_WITH_${_f})
      set(CHUDWARE_WITH_${_f} "${AICAD_WITH_${_f}}" CACHE BOOL
          "migrated from AICAD_WITH_${_f}" FORCE)
      unset(AICAD_WITH_${_f} CACHE)
    endif()
  endforeach()
  unset(AICAD_WITH_NETGEN CACHE)
  unset(CHUDWARE_WITH_NETGEN CACHE)
  foreach(_dead NETGEN_DLLS NETGEN_IMPORT_LIB NETGEN_INCLUDE_DIRS NETGEN_ROOT
                NETGEN_VERSION NETGEN_ZLIB_DLL)
    unset(${_dead} CACHE)
  endforeach()

  # lib3mf's Linux SDK is x86-64 only.
  if(WIN32 OR (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$"))
    set(_subdep_default ON)
  else()
    set(_subdep_default OFF)
  endif()
  set(_def_lib3mf ${_subdep_default})
  set(_def_opennurbs ${_subdep_default})
  if(_have_lib3mf)
    set(_def_lib3mf ON)
  endif()
  if(_have_opennurbs)
    set(_def_opennurbs ON)
  endif()
  option(CHUDWARE_WITH_LIB3MF
    "lib3mf 3MF reader/writer (doc/formats.cpp)" ${_def_lib3mf})
  option(CHUDWARE_WITH_OPENNURBS
    "openNURBS Rhino .3dm reader/writer (doc/formats.cpp)" ${_def_opennurbs})
  option(CHUDWARE_WITH_POLYMESH
    "Polyhedral-FEA volume meshing and adaptive refinement" ON)

  # --- P55r: lib3mf 3MF reader/writer (BSD — clean to link/distribute) -------
  # Provision the SAME lib3mf 2.5.0 the retired Python engine wrapped
  # via the `lib3mf` wheel, so the 3MF mesh extraction (vertex coords +
  # triangle indices) is bit-identical. The header-only CppDynamic binding lives
  # ONLY in doc/formats.cpp and dlopens lib3mf.dll at runtime (no import lib on
  # the link line); chudware_doc compiles with CHUDWARE_WITH_LIB3MF + the binding's
  # include dir, and lib3mf.dll is staged next to libchudware.dll below.
  if(CHUDWARE_WITH_LIB3MF)
    include(ProvisionLib3mf)
  endif()

  # --- P55s: openNURBS (Rhino .3dm read/write) — MIT-ish, built FROM SOURCE ---
  # Provision + build opennurbsStatic from the SAME rhino3dm v8.17.0 the retired
  # Python engine wrapped via the `rhino3dm 8.17.0` wheel, so the
  # .3dm mesh extraction (ON_Mesh m_V float32 + m_F quad/tri) is bit-identical.
  # opennurbs.h lives ONLY in the chudware_3dm plugin (doc/formats_3dm_plugin.cpp), which
  # links opennurbsStatic and is loaded lazily by doc/formats.cpp — see chudware_3dm below.
  if(CHUDWARE_WITH_OPENNURBS)
    include(ProvisionOpenNURBS)
  endif()

  # --- Polyhedral-FEA: the sole FEA volume mesher -----------------------------
  if(CHUDWARE_WITH_POLYMESH)
    include(ProvisionPolymesh)

    add_library(chudware_mesh STATIC
      sim/mesher.cpp
      sim/mesh_departure.cpp
      sim/mesh_quality.cpp
      sim/loose_elements.cpp
      sim/inner_corner.cpp
      sim/mesh_size_band.cpp
      sim/glued_sheets.cpp
      sim/sheet_mesh.cpp
      sim/shaking_study.cpp
      sim/input_scatter.cpp
      sim/body_load.cpp
      sim/heat_load.cpp
      sim/fea_run.cpp
      sim/fea_fatigue.cpp
      sim/fea_adaptive.cpp
      sim/vtu_writer.cpp)
    target_include_directories(chudware_mesh
      PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
      PRIVATE ${OpenCASCADE_INCLUDE_DIR})
    target_compile_definitions(chudware_mesh PRIVATE CHUDWARE_WITH_POLYMESH
      "CHUDWARE_POLYMESH_COMMIT=\"${POLYMESH_COMMIT}\"")
    target_compile_features(chudware_mesh PRIVATE cxx_std_20)
    target_link_libraries(chudware_mesh
      PUBLIC chudware_sim nlohmann_json::nlohmann_json)
    if(POLYMESH_ADVISOR_ENABLED)
      target_link_libraries(chudware_mesh PRIVATE polymesh::advisor ${CMAKE_DL_LIBS} chudware_source_paths)
      target_compile_definitions(chudware_source_paths PRIVATE
        CHUDWARE_POLYMESH_ADVISOR_SOURCE_DIR="${POLYMESH_ADVISOR_SOURCE_DIR}")
      target_compile_definitions(chudware_mesh PRIVATE
        CHUDWARE_WITH_POLYMESH_ADVISOR
        "CHUDWARE_POLYMESH_ADVISOR_PACKAGE_DIR=\"${POLYMESH_ADVISOR_PACKAGE_DIR}\""
        "CHUDWARE_POLYMESH_MODEL_REVISION=\"${POLYMESH_MODEL_REVISION}\"")
    else()
      target_link_libraries(chudware_mesh PRIVATE polymesh::pipeline)
    endif()
    set_property(TARGET chudware_mesh PROPERTY
      MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
  endif()
  # Smoke test: box -> volume (BRepGProp) -> tessellation (BRepMesh). Proves the
  # auto-provisioned kernel is found, linked, and runnable end to end.
  add_executable(occt_smoke geom/occt_smoke.cpp)
  target_include_directories(occt_smoke PRIVATE ${OpenCASCADE_INCLUDE_DIR})
  # Minimal toolkit set for box + volume (BRepGProp) + mesh (BRepMesh) — avoids
  # forcing the Tcl/VTK/visualization DLLs to load at startup.
  target_link_libraries(occt_smoke PRIVATE
    TKernel TKMath TKG2d TKG3d TKGeomBase TKGeomAlgo TKBRep TKTopAlgo TKPrim TKMesh)
  set_target_properties(occt_smoke PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_test(NAME occt_smoke COMMAND occt_smoke)
  # Prepend the OCCT toolkit + 3rdparty DLL dirs to PATH for the test run, via
  # ENVIRONMENT_MODIFICATION path_list_prepend (handles the path separator
  # correctly — a plain ENVIRONMENT "PATH=a;b" would be mangled by CMake's list ;).
  set(_occt_envmod "PATH=path_list_prepend:${OCCT_DLL_DIR}")
  foreach(_b ${OCCT_3RDPARTY_BINS})
    list(APPEND _occt_envmod "PATH=path_list_prepend:${_b}")
  endforeach()
  set_tests_properties(occt_smoke PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- Wave 2 geom kernel: OCCT tessellation -> AICM emitter -----------------
  # tessellate.cpp + features.cpp + profile.cpp (OCCT) on top of the OCCT-free
  # aicm.cpp writer. profile.cpp compiles solved sketches (nlohmann::json) into
  # planar faces (lifted via chudware_geom's SketchPlane), so this lib now also links
  # chudware_geom (SketchPlane/Eigen) and nlohmann_json.
  add_library(chudware_geom_occt STATIC
    geom/delabella.cpp
    geom/sweep_triangulate.cpp
    geom/tessellate.cpp
    geom/optimal_box.cpp
    geom/geometry_analysis.cpp
    geom/assembly_clearance.cpp
    geom/swept_mesh.cpp
    geom/minimum_distance.cpp
    geom/common_check.cpp
    geom/near_part.cpp
    geom/line_volumes.cpp
    geom/same_boundary.cpp
    geom/hull_gap.cpp
    geom/edge_analysis.cpp
    geom/features.cpp
    geom/profile.cpp
    geom/profile3d.cpp
    geom/booleans.cpp
    geom/cut_builder.cpp
    geom/exact_volume.cpp
    geom/repeated_rims.cpp
    geom/body_parts.cpp
    geom/widened_outline.cpp
    geom/op_history.cpp
    util/process_isolation.cpp
    geom/blend_sweep.cpp
    geom/dress.cpp
    geom/self_check.cpp
    geom/fillet_runoff.cpp
    geom/shell_sections.cpp
    geom/transform.cpp
    geom/fit.cpp
    geom/wall_thickness.cpp
    geom/joint_finder.cpp
    geom/hole.cpp
    geom/sheetmetal.cpp
    geom/weldment.cpp
    geom/surfacing.cpp
    geom/curves.cpp
    geom/thread.cpp
    geom/text.cpp
    doc/drawing.cpp
    doc/hlr_pairs.cpp
    sim/overlay.cpp
    geom/aicm.cpp)
  target_include_directories(chudware_geom_occt PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${OpenCASCADE_INCLUDE_DIR})
  # Modelling toolkits for box/prism (TKPrim), revolve (TKPrim), polygon->face->wire
  # (TKBRep/TKTopAlgo), adaptors + GC_MakeArcOfCircle (TKGeomBase/TKGeomAlgo), mesh
  # (TKMesh), healing (TKShHealing). booleans.cpp adds Fuse/Cut/Common (TKBO) and
  # dress.cpp adds MakeFillet/MakeChamfer (TKFillet). chudware_geom brings SketchPlane +
  # Eigen3::Eigen; nlohmann_json for the solved-entity dicts profile.cpp consumes.
  target_link_libraries(chudware_geom_occt PUBLIC
    chudware_geom
    chudware_prof   # per-phase sim timers (sim/overlay.cpp overlay_* studies)
    chudware_util   # aicm_handoff publish for sim/overlay AICM
    nlohmann_json::nlohmann_json
    ${CMAKE_DL_LIBS}
    TKernel TKMath TKG2d TKG3d TKGeomBase TKGeomAlgo
    TKBRep TKTopAlgo TKPrim TKMesh TKShHealing TKBO TKFillet
    # TKHLR: hidden-line removal (HLRBRep_Algo / HLRBRep_HLRToShape) for the 2D
    # drawing projection (doc/drawing.cpp).
    TKHLR
    # TKOffset: shell (BRepOffsetAPI_MakeThickSolid) + draft (BRepOffsetAPI_DraftAngle)
    # + loft (BRepOffsetAPI_ThruSections).
    TKOffset
    # TKV3d: StdPrs_BRepFont + StdPrs_BRepTextBuilder (FreeType glyph -> B-rep faces) for
    # the `text` emboss/engrave feature (geom/text.cpp). Pulls the FreeType-backed Font
    # package; its DLL is already staged by chudware_occt_copy_dlls.
    TKV3d
    # Data-exchange (doc/formats.cpp): the NON-CAF control classes — STEPControl_*
    # (TKDESTEP), IGESControl_* (TKDEIGES), StlAPI_Writer + RWStl (TKDESTL) over the XS
    # base (TKXSBase).
    TKDESTEP TKDEIGES TKDESTL TKXSBase
    # Mesh lane (P27): OCCT 7.9.3 splits the mesh readers/writers into per-format DE
    # toolkits — RWObj is in TKDEOBJ, RWGltf in TKDEGLTF, RWStl in TKDESTL (above), all
    # over the RWMesh base in TKRWMesh. The glTF reader/writer are XCAF-document-based
    # (RWGltf_CafReader/Writer), so we also bring the OCAF/XCAF stack (TKXCAF/TKLCAF/
    # TKCDF + the Bin persistence drivers TKBin/TKBinL/TKBinXCAF that XCAFApp_Application
    # ::NewDocument("BinXCAF") needs). OBJ/STL import use the non-CAF Poly_Triangulation
    # API (RWObj::ReadFile / RWStl::ReadFile); OBJ/PLY export use hand writers. All these
    # toolkit DLLs are already staged by chudware_occt_copy_dlls (copy_directory of the
    # whole OCCT bin dir).
    TKRWMesh TKDEOBJ TKDEGLTF TKXCAF TKLCAF TKCDF TKBin TKBinL TKBinXCAF)

  # --- Polyhedral-FEA wiring and focused mesh tests ---------------------------
  if(CHUDWARE_WITH_POLYMESH)
    target_link_libraries(chudware_mesh PRIVATE chudware_geom_occt)

    set(_fea_envmod "PATH=path_list_prepend:${OCCT_DLL_DIR}")
    foreach(_b ${OCCT_3RDPARTY_BINS})
      list(APPEND _fea_envmod "PATH=path_list_prepend:${_b}")
    endforeach()
    if(POLYMESH_ADVISOR_ENABLED AND WIN32)
      get_filename_component(_polymesh_ort_bin
        "${POLYMESH_ONNXRUNTIME_RUNTIME}" DIRECTORY)
      list(APPEND _fea_envmod
        "PATH=path_list_prepend:${_polymesh_ort_bin}")
    endif()

    add_executable(test_fatigue tests/test_fatigue.cpp)
    target_include_directories(test_fatigue PRIVATE ${doctest_SOURCE_DIR})
    target_link_libraries(test_fatigue PRIVATE chudware_mesh chudware_geom_occt)
    set_target_properties(test_fatigue PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    add_test(NAME fatigue COMMAND test_fatigue)
    set_tests_properties(fatigue PROPERTIES
      ENVIRONMENT_MODIFICATION "${_fea_envmod}")

    # End-to-end STEP -> tet4/tet10 -> static/adaptive solve coverage.
    add_executable(test_mesh tests/test_mesh.cpp)
    target_include_directories(test_mesh PRIVATE
      ${doctest_SOURCE_DIR} ${OpenCASCADE_INCLUDE_DIR})
    target_link_libraries(test_mesh PRIVATE chudware_mesh chudware_geom_occt)
    set_target_properties(test_mesh PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    chudware_polymesh_stage_runtime(test_mesh)
    add_test(NAME mesh COMMAND test_mesh)
    set_tests_properties(mesh PROPERTIES RUN_SERIAL TRUE
      ENVIRONMENT_MODIFICATION "${_fea_envmod}")

    add_executable(fea_profile tools/fea_profile.cpp)
    target_include_directories(fea_profile PRIVATE ${OpenCASCADE_INCLUDE_DIR})
    target_link_libraries(fea_profile PRIVATE
      chudware_mesh chudware_geom_occt chudware_prof)
    set_target_properties(fea_profile PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

    add_executable(test_mesh_quality tests/test_mesh_quality.cpp)
    target_include_directories(test_mesh_quality PRIVATE
      ${doctest_SOURCE_DIR} ${OpenCASCADE_INCLUDE_DIR})
    target_link_libraries(test_mesh_quality PRIVATE
      chudware_mesh chudware_geom_occt)
    set_target_properties(test_mesh_quality PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    add_test(NAME mesh_quality COMMAND test_mesh_quality)
    set_tests_properties(mesh_quality PROPERTIES
      ENVIRONMENT_MODIFICATION "${_fea_envmod}")

    add_executable(test_mesh_shape tests/test_mesh_shape.cpp)
    target_include_directories(test_mesh_shape PRIVATE
      ${doctest_SOURCE_DIR} ${OpenCASCADE_INCLUDE_DIR})
    target_link_libraries(test_mesh_shape PRIVATE
      chudware_mesh chudware_geom_occt polymesh::geom)
    set_target_properties(test_mesh_shape PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    add_test(NAME mesh_shape COMMAND test_mesh_shape)
    set_tests_properties(mesh_shape PROPERTIES
      PROCESSORS 2 ENVIRONMENT_MODIFICATION "${_fea_envmod}")

    add_executable(test_mesher_advanced tests/test_mesher_advanced.cpp)
    target_include_directories(test_mesher_advanced PRIVATE ${OpenCASCADE_INCLUDE_DIR})
    target_link_libraries(test_mesher_advanced PRIVATE
      chudware_mesh chudware_geom_occt chudware_source_paths chudware_doctest_main)
    set_target_properties(test_mesher_advanced PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    # The bore contract's full-size success case needs the supernodal solver; scalar-LDLT
    # builds (Windows/macOS releases ship without CHOLMOD) run a reduced model instead.
    if(CHUDWARE_WITH_CHOLMOD AND CHOLMOD_INCLUDE_DIR AND CHOLMOD_LIBRARY)
      target_compile_definitions(test_mesher_advanced PRIVATE CHUDWARE_WITH_CHOLMOD)
    endif()
    # The longest test of the suite, so its cases run as three tests side by side.
    # mesher_advanced takes every case the other two do not name: a new case always runs.
    set(_mesher_contact "contact:*")
    set(_mesher_thin "thin ring*,camera cradle*,prop guard*")
    add_test(NAME mesher_advanced COMMAND test_mesher_advanced "-tce=${_mesher_contact},${_mesher_thin}")
    add_test(NAME mesher_contact COMMAND test_mesher_advanced "-tc=${_mesher_contact}")
    add_test(NAME mesher_thin_parts COMMAND test_mesher_advanced "-tc=${_mesher_thin}")
    # PROCESSORS leaves room for the solver threads, since the cases limit their own wall time.
    # TIMEOUT overrides `ctest --timeout 900` in the release legs: the contact cases mesh and
    # solve 150k-420k element models, which the 2017 Intel iMac runner cannot finish in 900 s.
    set_tests_properties(mesher_advanced mesher_contact mesher_thin_parts PROPERTIES
      PROCESSORS 2 TIMEOUT 3600 ENVIRONMENT_MODIFICATION "${_fea_envmod}")
    # The reduced plate that builds without CHOLMOD run was once answered where the full one
    # was refused.
    if(CHUDWARE_WITH_CHOLMOD AND CHOLMOD_INCLUDE_DIR AND CHOLMOD_LIBRARY)
      add_test(NAME mesher_contact_reduced COMMAND test_mesher_advanced
        "-tc=contact: a sub-mm interface*" "-sc=an 8 GiB*,a plate pushed off its seat*")
      set_tests_properties(mesher_contact_reduced PROPERTIES PROCESSORS 2 TIMEOUT 900
        ENVIRONMENT "CHUDWARE_FEA_SOLVER=ldlt" ENVIRONMENT_MODIFICATION "${_fea_envmod}")
    endif()
    # A propeller guard case needs most of its time limit even with the machine to itself.
    set_tests_properties(mesher_thin_parts PROPERTIES RUN_SERIAL TRUE)

    # Thin-wall tet10: mid-edge projection folds elements when the element size
    # is comparable to the wall thickness, which used to refuse the whole study
    # ("invalid or folded quadratic boundary face") and force it back to tet4.
    add_executable(test_tet10_thin_wall tests/test_tet10_thin_wall.cpp)
    target_include_directories(test_tet10_thin_wall PRIVATE
      ${doctest_SOURCE_DIR} ${OpenCASCADE_INCLUDE_DIR})
    target_link_libraries(test_tet10_thin_wall PRIVATE
      chudware_mesh chudware_geom_occt)
    set_target_properties(test_tet10_thin_wall PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    chudware_polymesh_stage_runtime(test_tet10_thin_wall)
    add_test(NAME tet10_thin_wall COMMAND test_tet10_thin_wall)
    set_tests_properties(tet10_thin_wall PROPERTIES RUN_SERIAL TRUE
      ENVIRONMENT_MODIFICATION "${_fea_envmod}")

    # One row of elements through tubes with holes, cones, domes and bent sheets.
    add_executable(test_sheet_mesh tests/test_sheet_mesh.cpp)
    target_include_directories(test_sheet_mesh PRIVATE
      ${doctest_SOURCE_DIR} ${OpenCASCADE_INCLUDE_DIR})
    target_link_libraries(test_sheet_mesh PRIVATE
      chudware_mesh chudware_geom_occt)
    set_target_properties(test_sheet_mesh PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    chudware_polymesh_stage_runtime(test_sheet_mesh)
    add_test(NAME sheet_mesh COMMAND test_sheet_mesh)
    set_tests_properties(sheet_mesh PROPERTIES ENVIRONMENT_MODIFICATION "${_fea_envmod}")

    # Mechanism gate: a component that reaches no fixture is rigid-body free, and
    # the equilibrium residual cannot see it (a mechanism carries no load, so the
    # residual is tiny BECAUSE the model is broken). Two disjoint boxes in one
    # compound must refuse; one box must solve and report plausible motion.
    add_executable(test_mesh_mechanism tests/test_mesh_mechanism.cpp)
    target_include_directories(test_mesh_mechanism PRIVATE
      ${doctest_SOURCE_DIR} ${OpenCASCADE_INCLUDE_DIR})
    target_link_libraries(test_mesh_mechanism PRIVATE
      chudware_mesh chudware_geom_occt)
    set_target_properties(test_mesh_mechanism PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    chudware_polymesh_stage_runtime(test_mesh_mechanism)
    add_test(NAME mesh_mechanism COMMAND test_mesh_mechanism)
    set_tests_properties(mesh_mechanism PROPERTIES RUN_SERIAL TRUE
      ENVIRONMENT_MODIFICATION "${_fea_envmod}")

    add_executable(test_fixed_face_stress tests/test_fixed_face_stress.cpp)
    target_include_directories(test_fixed_face_stress PRIVATE
      ${doctest_SOURCE_DIR} ${OpenCASCADE_INCLUDE_DIR})
    target_link_libraries(test_fixed_face_stress PRIVATE
      chudware_mesh chudware_geom_occt)
    set_target_properties(test_fixed_face_stress PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    chudware_polymesh_stage_runtime(test_fixed_face_stress)
    add_test(NAME fixed_face_stress COMMAND test_fixed_face_stress)
    set_tests_properties(fixed_face_stress PROPERTIES
      ENVIRONMENT_MODIFICATION "${_fea_envmod}")

    # How far an answer moves with its inputs.
    add_executable(test_input_scatter tests/test_input_scatter.cpp)
    target_include_directories(test_input_scatter PRIVATE ${doctest_SOURCE_DIR})
    target_link_libraries(test_input_scatter PRIVATE chudware_mesh)
    set_target_properties(test_input_scatter PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    chudware_polymesh_stage_runtime(test_input_scatter)
    add_test(NAME input_scatter COMMAND test_input_scatter)
    set_tests_properties(input_scatter PROPERTIES ENVIRONMENT_MODIFICATION "${_fea_envmod}")

    # Supports that give way instead of rigid ones.
    add_executable(test_soft_supports tests/test_soft_supports.cpp)
    target_include_directories(test_soft_supports PRIVATE ${doctest_SOURCE_DIR})
    target_link_libraries(test_soft_supports PRIVATE chudware_mesh)
    set_target_properties(test_soft_supports PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    chudware_polymesh_stage_runtime(test_soft_supports)
    add_test(NAME soft_supports COMMAND test_soft_supports)
    set_tests_properties(soft_supports PROPERTIES ENVIRONMENT_MODIFICATION "${_fea_envmod}")

    # Loose elements: a fixture or load on elements that hang on the part by their corners is
    # refused or named, and a headline value there is marked with the value elsewhere.
    add_executable(test_loose_elements tests/test_loose_elements.cpp)
    target_include_directories(test_loose_elements PRIVATE
      ${doctest_SOURCE_DIR} ${OpenCASCADE_INCLUDE_DIR})
    target_link_libraries(test_loose_elements PRIVATE
      chudware_mesh chudware_geom_occt)
    set_target_properties(test_loose_elements PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    chudware_polymesh_stage_runtime(test_loose_elements)
    add_test(NAME loose_elements COMMAND test_loose_elements)
    set_tests_properties(loose_elements PROPERTIES RUN_SERIAL TRUE
      ENVIRONMENT_MODIFICATION "${_fea_envmod}")

    # Sharp inner corners: the peak there rises with every finer mesh at the rate the theory gives,
    # is marked with the value elsewhere, and a peak that settles is left alone.
    add_executable(test_inner_corner tests/test_inner_corner.cpp)
    target_include_directories(test_inner_corner PRIVATE
      ${doctest_SOURCE_DIR} ${OpenCASCADE_INCLUDE_DIR})
    target_link_libraries(test_inner_corner PRIVATE
      chudware_mesh chudware_geom_occt)
    set_target_properties(test_inner_corner PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    chudware_polymesh_stage_runtime(test_inner_corner)
    add_test(NAME inner_corner COMMAND test_inner_corner)
    set_tests_properties(inner_corner PROPERTIES RUN_SERIAL TRUE
      ENVIRONMENT_MODIFICATION "${_fea_envmod}")

    # What a result keeps for its animation: transient states, proportionality, frequencies.
    add_executable(test_animation_states tests/test_animation_states.cpp)
    target_include_directories(test_animation_states PRIVATE
      ${doctest_SOURCE_DIR} ${OpenCASCADE_INCLUDE_DIR})
    target_link_libraries(test_animation_states PRIVATE
      chudware_mesh chudware_geom_occt)
    set_target_properties(test_animation_states PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    chudware_polymesh_stage_runtime(test_animation_states)
    add_test(NAME animation_states COMMAND test_animation_states)
    set_tests_properties(animation_states PROPERTIES RUN_SERIAL TRUE
      ENVIRONMENT_MODIFICATION "${_fea_envmod}")

    # Own weight, steady acceleration and rotation against theory.
    add_executable(test_body_load tests/test_body_load.cpp)
    target_include_directories(test_body_load PRIVATE
      ${doctest_SOURCE_DIR} ${OpenCASCADE_INCLUDE_DIR})
    target_link_libraries(test_body_load PRIVATE
      chudware_mesh chudware_geom_occt)
    set_target_properties(test_body_load PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    chudware_polymesh_stage_runtime(test_body_load)
    add_test(NAME body_load COMMAND test_body_load)
    set_tests_properties(body_load PROPERTIES RUN_SERIAL TRUE
      ENVIRONMENT_MODIFICATION "${_fea_envmod}")

    # A part that moves more than its own size: no safety factor, and no result far beyond it.
    add_executable(test_part_movement tests/test_part_movement.cpp)
    target_include_directories(test_part_movement PRIVATE
      ${doctest_SOURCE_DIR} ${OpenCASCADE_INCLUDE_DIR})
    target_link_libraries(test_part_movement PRIVATE
      chudware_mesh chudware_geom_occt)
    set_target_properties(test_part_movement PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    chudware_polymesh_stage_runtime(test_part_movement)
    add_test(NAME part_movement COMMAND test_part_movement)
    set_tests_properties(part_movement PROPERTIES RUN_SERIAL TRUE
      ENVIRONMENT_MODIFICATION "${_fea_envmod}")

    # Cyclic-sector gate: a 90 deg sector of a wheel disc must mesh AND
    # solve at tet4 and tet10, at an automatic size and at an explicit one. The
    # live defect it pins: polymesh's graded fill emits left-handed tet4 cells on
    # a sector's sharp wedge edges, promote_to_quadratic declines exactly those,
    # and the extract stage then refused the whole study with "unsupported tet4
    # connectivity" on a valid solid.
    add_executable(test_mesh_sector tests/test_mesh_sector.cpp)
    target_include_directories(test_mesh_sector PRIVATE
      ${doctest_SOURCE_DIR} ${OpenCASCADE_INCLUDE_DIR})
    target_link_libraries(test_mesh_sector PRIVATE
      chudware_mesh chudware_geom_occt)
    set_target_properties(test_mesh_sector PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    chudware_polymesh_stage_runtime(test_mesh_sector)
    add_test(NAME mesh_sector COMMAND test_mesh_sector)
    set_tests_properties(mesh_sector PROPERTIES RUN_SERIAL TRUE
      ENVIRONMENT_MODIFICATION "${_fea_envmod}")

    add_executable(test_sim_cache tests/test_sim_cache.cpp)
    target_include_directories(test_sim_cache PRIVATE
      ${doctest_SOURCE_DIR} ${OpenCASCADE_INCLUDE_DIR})
    target_link_libraries(test_sim_cache PRIVATE
      chudware_mesh chudware_doc chudware_geom_occt chudware_sim
      chudware_sketch chudware_geom chudware_util chudware_piping)
    set_target_properties(test_sim_cache PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    add_test(NAME sim_cache COMMAND test_sim_cache)
    set_tests_properties(sim_cache PROPERTIES
      ENVIRONMENT_MODIFICATION "${_fea_envmod}")
  endif()

  # FEA boundary-surface extractor: fea_surface_body (the result-plot display surface,
  # so a bent beam renders curved). No STEP/mesher — builds structured tet meshes in
  # code — but fea_surface_body lives in chudware_geom_occt, so it links + needs OCCT DLLs.
  add_executable(test_overlay_surface tests/test_overlay_surface.cpp)
  target_include_directories(test_overlay_surface PRIVATE
    ${doctest_SOURCE_DIR} ${OpenCASCADE_INCLUDE_DIR})
  target_link_libraries(test_overlay_surface PRIVATE chudware_geom_occt)
  set_target_properties(test_overlay_surface PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_test(NAME overlay_surface COMMAND test_overlay_surface)
  set_tests_properties(overlay_surface PROPERTIES
    ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # Regenerator for the committed result-contour AICM fixture used by the
  # CHUDWARE_SHOT=fea_overlay headless scenario. Builds a structured cantilever tet mesh in
  # code, runs the real solver, and skins/maps it through the production overlay path.
  # Run by hand to refresh contracts/fixtures/sim2_cantilever_result.aicm.
  add_executable(gen_sim2_result_fixture tests/gen_sim2_result_fixture.cpp)
  target_include_directories(gen_sim2_result_fixture PRIVATE ${OpenCASCADE_INCLUDE_DIR})
  target_link_libraries(gen_sim2_result_fixture PRIVATE chudware_geom_occt chudware_sim)
  set_target_properties(gen_sim2_result_fixture PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  # surf_replace_face_solid heal regression (cut-through + coincident-patch cases).
  # Own file/target (test_surfacing / core/tests/test_surfacing.cpp is the separate
  # ruled/fill/boundary body-edge-selector suite).
  add_executable(test_surf_replace_face_heal tests/test_surf_replace_face_heal.cpp)
  target_include_directories(test_surf_replace_face_heal PRIVATE
    ${doctest_SOURCE_DIR} ${OpenCASCADE_INCLUDE_DIR})
  target_link_libraries(test_surf_replace_face_heal PRIVATE chudware_geom_occt)
  set_target_properties(test_surf_replace_face_heal PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_test(NAME surf_replace_face_heal COMMAND test_surf_replace_face_heal)
  set_tests_properties(surf_replace_face_heal PROPERTIES
    ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # Verification: tessellate -> write_aicm -> the GUI's render::parseAicm round-trip.
  add_executable(test_geom_aicm
    tests/test_geom_aicm.cpp)
  target_include_directories(test_geom_aicm PRIVATE
    ${doctest_SOURCE_DIR}
    ${OpenCASCADE_INCLUDE_DIR})
  target_link_libraries(test_geom_aicm PRIVATE chudware_geom_occt chudware_host_aicm_loader)
  set_target_properties(test_geom_aicm PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_test(NAME geom_aicm COMMAND test_geom_aicm)
  # Same OCCT DLL PATH prepend as occt_smoke so the test can load TKernel et al.
  set_tests_properties(geom_aicm PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- Wave 2 milestone: solved sketch -> profile -> extrude/revolve ---------
  # End-to-end: chudware::sketch::solve_sketch -> faces_from_solved_sketch ->
  # extrude_face/revolve_face -> tessellate -> write_aicm -> the GUI's render::parseAicm.
  # Links chudware_sketch for solve_sketch (chudware_geom_occt already brings the geom
  # kernel + chudware_geom + nlohmann_json transitively).
  add_executable(test_profile_extrude
    tests/test_profile_extrude.cpp)
  target_include_directories(test_profile_extrude PRIVATE
    ${doctest_SOURCE_DIR}
    ${OpenCASCADE_INCLUDE_DIR})
  target_link_libraries(test_profile_extrude PRIVATE
    chudware_geom_occt chudware_sketch chudware_geom chudware_host_aicm_loader)
  set_target_properties(test_profile_extrude PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_test(NAME profile_extrude COMMAND test_profile_extrude)
  # Same OCCT DLL PATH prepend so the test can load TKernel et al.
  set_tests_properties(profile_extrude PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- Wave 2 milestone: boolean + dress-up ops compose into real parts ------
  # End-to-end: make_box/extrude_face base -> fuse/cut/common (booleans.h) +
  # fillet/chamfer (dress.h) -> tessellate -> write_aicm -> the GUI's render::parseAicm.
  # Same wiring as test_profile_extrude (chudware_geom_occt now carries TKBO/TKFillet).
  add_executable(test_ops
    tests/test_ops.cpp)
  target_include_directories(test_ops PRIVATE ${OpenCASCADE_INCLUDE_DIR})
  target_link_libraries(test_ops PRIVATE
    chudware_geom_occt chudware_sketch chudware_geom chudware_host_aicm_loader chudware_source_paths chudware_doctest_main)
  set_target_properties(test_ops PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_test(NAME ops COMMAND test_ops)
  # Same OCCT DLL PATH prepend so the test can load TKernel et al.
  set_tests_properties(ops PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- Sweep robustness: geom::sweep_profile (MakePipeShell) + helix paths ----
  # Pure-geom analytic suite: cylinder / hollow tube / 3-turn helix coil / L-elbow
  # swept-volume checks proving the kernel caps into valid solids on curved spines.
  add_executable(test_sweep
    tests/test_sweep.cpp)
  target_include_directories(test_sweep PRIVATE
    ${doctest_SOURCE_DIR}
    ${OpenCASCADE_INCLUDE_DIR})
  target_link_libraries(test_sweep PRIVATE
    chudware_geom_occt chudware_geom)
  set_target_properties(test_sweep PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_test(NAME sweep COMMAND test_sweep)
  set_tests_properties(sweep PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- Sketch arc + path-wire: profile.cpp edge/wire builder (round-3 N-2 / N-3) -----
  # arc `ccw` honored + degrees, and a mixed line+arc path stitches across a float gap.
  add_executable(test_profile_arc
    tests/test_profile_arc.cpp)
  target_include_directories(test_profile_arc PRIVATE
    ${doctest_SOURCE_DIR}
    ${OpenCASCADE_INCLUDE_DIR})
  target_link_libraries(test_profile_arc PRIVATE
    chudware_geom_occt chudware_geom)
  set_target_properties(test_profile_arc PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_test(NAME profile_arc COMMAND test_profile_arc)
  set_tests_properties(profile_arc PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- Import / save round-trip: N-8 bake, N-5 multi-body, N-4 + manual-open routing --
  add_executable(test_import_roundtrip
    tests/test_import_roundtrip.cpp)
  target_include_directories(test_import_roundtrip PRIVATE
    ${doctest_SOURCE_DIR}
    ${OpenCASCADE_INCLUDE_DIR})
  target_link_libraries(test_import_roundtrip PRIVATE
    chudware_doc chudware_geom_occt chudware_sketch chudware_geom chudware_host_aicm_loader)
  set_target_properties(test_import_roundtrip PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  if(CHUDWARE_WITH_POLYMESH)
    target_link_libraries(test_import_roundtrip PRIVATE chudware_mesh)
    target_compile_definitions(test_import_roundtrip PRIVATE CHUDWARE_WITH_POLYMESH)
    chudware_polymesh_stage_runtime(test_import_roundtrip)
  endif()
  if(CHUDWARE_WITH_OPENNURBS)
    target_compile_definitions(test_import_roundtrip PRIVATE CHUDWARE_WITH_OPENNURBS)
  endif()
  add_test(NAME import_roundtrip COMMAND test_import_roundtrip)
  set_tests_properties(import_roundtrip PROPERTIES RUN_SERIAL TRUE
    ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # Standalone hostile SolidWorks parser fixtures; no daemon or geometry sewing.
  add_executable(test_solidworks_bounds tests/test_solidworks_bounds.cpp)
  target_include_directories(test_solidworks_bounds PRIVATE
    ${doctest_SOURCE_DIR} ${OpenCASCADE_INCLUDE_DIR})
  target_link_libraries(test_solidworks_bounds PRIVATE chudware_miniz)
  set_target_properties(test_solidworks_bounds PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_test(NAME solidworks_bounds COMMAND test_solidworks_bounds)
  # Standalone hostile STL/PLY parser fixtures: production reader translation units only.
  foreach(_bounds_test IN ITEMS test_stl_bounds test_ply_bounds test_sat_bounds)
    add_executable(${_bounds_test} tests/${_bounds_test}.cpp)
    target_include_directories(${_bounds_test} PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR} ${doctest_SOURCE_DIR} ${OpenCASCADE_INCLUDE_DIR})
    target_link_libraries(${_bounds_test} PRIVATE chudware_miniz nlohmann_json::nlohmann_json)
    set_target_properties(${_bounds_test} PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    add_test(NAME ${_bounds_test} COMMAND ${_bounds_test})
  endforeach()

  # --- AutoCAD interchange: ACIS SAT/SAB read+write, native DWG (R2013+ data storage read,
  # R2000 write) and the R2000 DXF writer that carries ACIS solids. One executable each.
  foreach(_acad_test dwg_write dwg_native dxf_r2000 acis_read acis_write)
    add_executable(test_${_acad_test} tests/test_${_acad_test}.cpp)
    target_include_directories(test_${_acad_test} PRIVATE
      ${doctest_SOURCE_DIR}
      ${OpenCASCADE_INCLUDE_DIR})
    target_link_libraries(test_${_acad_test} PRIVATE
      chudware_doc chudware_geom_occt chudware_sketch chudware_geom chudware_host_aicm_loader)
    set_target_properties(test_${_acad_test} PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    if(CHUDWARE_WITH_POLYMESH)
      target_link_libraries(test_${_acad_test} PRIVATE chudware_mesh)
      chudware_polymesh_stage_runtime(test_${_acad_test})
    endif()
    add_test(NAME ${_acad_test} COMMAND test_${_acad_test})
    set_tests_properties(${_acad_test} PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")
  endforeach()

  # MSVC /LTCG spends over an hour linking the same document kernel into these
  # small executables. Share that link in optimized Windows builds. CTest still
  # starts each suite in a fresh process with its own labels and environment.
  function(chudware_doc_test name)
    set(target test_${name})
    if(MSVC AND CMAKE_INTERPROCEDURAL_OPTIMIZATION)
      set(target test_doc_suites)
    endif()
    if(NOT TARGET ${target})
      add_executable(${target})
      target_include_directories(${target} PRIVATE ${OpenCASCADE_INCLUDE_DIR})
      target_link_libraries(${target} PRIVATE
        chudware_doc chudware_geom_occt chudware_sketch chudware_geom chudware_doctest_main)
      set_target_properties(${target} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
      # Each case's name and time as it ends, written at once on Windows too, so a suite
      # killed at its timeout names the case after the last one listed.
      if(WIN32)
        target_sources(${target} PRIVATE tests/doc_test_unbuffered.cpp)
      endif()
    endif()
    if(name STREQUAL "document")
      set(sources ${CHUDWARE_DOCUMENT_TEST_SOURCES})
    else()
      set(sources tests/test_${name}.cpp)
    endif()
    target_sources(${target} PRIVATE ${sources})
    if(ARGN)
      target_link_libraries(${target} PRIVATE ${ARGN})
    endif()
    if(target STREQUAL "test_doc_suites")
      # Preserve direct builds and the tests-<suite> dependencies.
      add_custom_target(test_${name})
      add_dependencies(test_${name} ${target})
      # A comma-separated set of exact filenames selects all parts of this suite.
      list(TRANSFORM sources REPLACE "^tests/" "*")
      list(JOIN sources "," source_filter)
      add_test(NAME ${name} COMMAND ${target} "--source-file=${source_filter}" --no-colors --duration=true)
      # A renamed file must not silently turn into a passing empty test.
      set_tests_properties(${name} PROPERTIES FAIL_REGULAR_EXPRESSION "test cases: +0 +[|]")
    else()
      add_test(NAME ${name} COMMAND ${target} --duration=true)
    endif()
  endfunction()

  # --- Assembly export: doc_export_file/step/estimate must world-place component bodies --
  # (regression for "file exports do nothing for assemblies" — exports compiled the
  # assembly doc as a part, which has no features, so the writer got zero bodies).
  chudware_doc_test(export_assembly)
  set_tests_properties(export_assembly PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- Assembly insert: asm_insert_component places components into the tree ---
  # Locks the host Insert Component contract (new assembly → insert source path →
  # component appears, first is fixed, second is floating).
  chudware_doc_test(insert_component)
  set_tests_properties(insert_component PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")
  # --- Portable file references: projects open across machines and OSes ---
  chudware_doc_test(portable_refs)
  set_tests_properties(portable_refs PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")
  # --- Geometry from other computers is read by the shape worker ---
  chudware_doc_test(foreign_shapes)
  set_tests_properties(foreign_shapes PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- simulate_motion: assembly kinematic sweep smoke test -------------------
  # Exercises doc_simulate_motion end-to-end: assembly + angle mate + sweep 0->90 deg.
  # Linked like test_export_assembly (needs STEP writer via chudware_geom_occt).
  chudware_doc_test(simulate_motion)
  set_tests_properties(simulate_motion PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- Wave 2 milestone: the document model — a rebuildable feature tree ------
  # core/doc/document.cpp orchestrates solve_sketch -> faces_from_solved_sketch ->
  # extrude/revolve -> fuse/cut/common -> fillet/chamfer into a part, keyed by
  # feature id, and RE-RUNS on a parameter edit (the parametric payoff). It links
  # chudware_geom_occt (the OCCT kernel + chudware_geom + nlohmann_json, transitively),
  # chudware_sketch (solve_sketch), and chudware_util (the expr evaluator for expr dims).
  add_library(chudware_doc STATIC
    doc/build_watch.cpp
    doc/mesh_ahead.cpp
    doc/past_meshes.cpp
    doc/document.cpp
    doc/document_dress.cpp
    doc/document_geometry.cpp
    doc/document_repair.cpp
    doc/document_sheet.cpp
    doc/document_solids.cpp
    doc/scad.cpp
    doc/scad_projection.cpp
    util/scad_process.cpp
    doc/selectors.cpp
    doc/picks.cpp
    ${CHUDWARE_SESSION_SOURCES}
    doc/motion_dynamics.cpp
    doc/recon.cpp
    doc/assembly.cpp
    doc/explode_plan.cpp
    doc/asm_disk_cache.cpp
    doc/sketch_geom.cpp
    doc/stepplus.cpp
    doc/validate.cpp
    doc/op_registry.cpp
    doc/formats.cpp
    doc/foreign_shapes.cpp
    doc/solidworks_tessellation.cpp
    doc/sldprt_native.cpp
    doc/dxf.cpp
    doc/dwg.cpp
    doc/dwg_write.cpp
    doc/dwg_native.cpp
    doc/acis_read.cpp
    doc/acis_write.cpp
    doc/pdfvec.cpp
    doc/svgvec.cpp
    doc/annot_draw.cpp
    doc/export2d.cpp
    doc/drawing_session.cpp
    cam/extract.cpp
    cam/sheet_extract.cpp)
  if(WIN32)
    target_sources(chudware_doc PRIVATE util/scad_process_windows.cpp)
    target_compile_definitions(chudware_doc PRIVATE _WIN32_WINNT=0x0A00)
    target_link_libraries(chudware_doc PUBLIC userenv advapi32 bcrypt ole32)
  elseif(APPLE)
    target_sources(chudware_doc PRIVATE util/scad_process_macos.cpp)
  endif()
  target_include_directories(chudware_doc PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${OpenCASCADE_INCLUDE_DIR})
  # 3MF (doc/formats.cpp): the lib3mf CppDynamic binding header + the enabling
  # define, PRIVATE so the binding stays confined to formats.cpp's TU and does
  # not leak onto chudware_doc's public include interface. (gated: CHUDWARE_WITH_LIB3MF —
  # formats.cpp compiles out its 3MF path when the define is absent.)
  if(CHUDWARE_WITH_LIB3MF)
    target_include_directories(chudware_doc PRIVATE ${LIB3MF_INCLUDE_DIR})
    target_compile_definitions(chudware_doc PRIVATE CHUDWARE_WITH_LIB3MF)
  endif()
  # openNURBS (.3dm): formats.cpp reaches openNURBS only through the C ABI of the
  # chudware_3dm plugin (defined below), so the engine no longer links opennurbsStatic and
  # never runs its static initialisation on load. The enabling define stays PRIVATE;
  # UNICODE/_UNICODE keep the Win32 API surface chudware_doc's TUs have always compiled
  # against. (gated: CHUDWARE_WITH_OPENNURBS — formats.cpp compiles out its .3dm path
  # when the define is absent.)
  if(CHUDWARE_WITH_OPENNURBS)
    target_compile_definitions(chudware_doc PRIVATE CHUDWARE_WITH_OPENNURBS UNICODE _UNICODE)
  endif()
  target_link_libraries(chudware_doc PUBLIC
    chudware_geom_occt chudware_sketch chudware_geom chudware_util chudware_sim
    chudware_mate
    chudware_miniz
    chudware_parts
    chudware_materials  # doc_eval_mass: registry density of the applied material
    chudware_cam        # cam/extract.cpp: turned-profile chaining (cam/turn/plan.h)
    nlohmann_json::nlohmann_json)
  if(WIN32)
    target_link_libraries(chudware_doc PUBLIC advapi32)
  endif()
  if(CHUDWARE_WITH_OPENNURBS)
    # The .3dm plugin: opennurbsStatic behind the minimal C ABI of doc/formats_3dm_abi.h.
    # formats.cpp loads it on first .3dm use from beside the module that holds it, so it
    # is built into the same bin/ as libchudware and the test binaries, and every consumer
    # of chudware_doc (the engine, tests) builds it.
    add_library(chudware_3dm SHARED doc/formats_3dm_plugin.cpp)
    target_include_directories(chudware_3dm PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR} ${OPENNURBS_INCLUDE_DIR})
    # UNICODE/_UNICODE are required by opennurbs.h (its ON_wString APIs assume the wide CRT).
    target_compile_definitions(chudware_3dm PRIVATE UNICODE _UNICODE)
    if(WIN32)
      target_link_libraries(chudware_3dm PRIVATE opennurbsStatic)
    else()
      # opennurbsStatic (MY_ZCALLOC -> it provides zcalloc/zcfree) and its bundled `zlib`
      # archive (which CALLS zcfree but, built with MY_ZCALLOC, doesn't define it) form a
      # circular static-lib dependency. MSVC's linker rescans automatically; GNU ld needs
      # both archives inside one --start-group/--end-group, which $<LINK_GROUP:RESCAN> emits.
      target_link_libraries(chudware_3dm PRIVATE "$<LINK_GROUP:RESCAN,opennurbsStatic,zlib>")
      if(NOT APPLE)
        # Export only the chudware_3dm_* entry points, not the archives' symbols.
        target_link_options(chudware_3dm PRIVATE "LINKER:--exclude-libs,ALL")
      endif()
    endif()
    set_target_properties(chudware_3dm PROPERTIES
      OUTPUT_NAME libchudware_3dm   # libchudware_3dm.{dll,so,dylib}
      PREFIX ""
      CXX_VISIBILITY_PRESET hidden
      VISIBILITY_INLINES_HIDDEN ON
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
      LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    chudware_version_resource(chudware_3dm libchudware_3dm.dll "Chudware Rhino file support")
    add_dependencies(chudware_doc chudware_3dm)
  endif()

  if(UNIX OR WIN32)
    add_executable(chudware-shape-build-worker util/shape_build_worker.cpp)
    target_link_libraries(chudware-shape-build-worker PRIVATE chudware_doc)
    set_target_properties(chudware-shape-build-worker PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    chudware_version_resource(chudware-shape-build-worker chudware-shape-build-worker.exe "Chudware geometry helper")
    if(APPLE)
      target_link_options(chudware-shape-build-worker PRIVATE -Wl,-dead_strip)
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
      # Every strict fillet spawns this executable. --as-needed drops the NEEDED entries that
      # --gc-sections leaves behind (CHOLMOD -> FlexiBLAS/OpenBLAS, CUDA, the visualization and
      # exchange toolkits); loading and initializing them was most of the worker's start-up.
      target_link_options(chudware-shape-build-worker PRIVATE -Wl,--gc-sections -Wl,--as-needed)
    endif()
  endif()

  # Verification: compile a document -> write_aicm -> the GUI's render::parseAicm, with
  # the parametric-rebuild case (same doc, two envs -> two solids). Same wiring as
  # test_ops; chudware_doc carries the OCCT toolkits transitively via chudware_geom_occt.
  chudware_doc_test(document chudware_host_aicm_loader chudware_ecad)
  # Same OCCT DLL PATH prepend so the test can load TKernel et al.
  set_tests_properties(document PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # Document-native mesh references remain separate from the modeled solids.
  chudware_doc_test(mesh_reference)
  set_tests_properties(mesh_reference PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  chudware_doc_test(scad_integration)
  set_tests_properties(scad_integration PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")
  set(_scad_tests scad scad_process scad_projection)
  if(WIN32)
    list(APPEND _scad_tests scad_process_windows)
  elseif(APPLE)
    list(APPEND _scad_tests scad_process_macos)
  endif()
  foreach(_scad_test IN LISTS _scad_tests)
    add_executable(test_${_scad_test} tests/test_${_scad_test}.cpp)
    target_include_directories(test_${_scad_test} PRIVATE
      ${doctest_SOURCE_DIR} ${OpenCASCADE_INCLUDE_DIR})
    target_link_libraries(test_${_scad_test} PRIVATE
      chudware_doc chudware_geom_occt chudware_sketch chudware_geom)
    set_target_properties(test_${_scad_test} PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    add_test(NAME ${_scad_test} COMMAND test_${_scad_test})
    set_tests_properties(${_scad_test} PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")
  endforeach()
  # test_scad_process runs its own binary as the renderer inside the bubblewrap
  # sandbox, which sees system libraries but not the build tree. Linkers that keep
  # every listed library (Fedora's) would record the build tree's libocl.so, which
  # the test never calls, and the sandboxed copy would fail to load (exit 127).
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_options(test_scad_process PRIVATE "LINKER:--as-needed")
  endif()
  if(WIN32)
    target_compile_definitions(test_scad_process_windows PRIVATE _WIN32_WINNT=0x0A00)
    target_link_libraries(test_scad_process_windows PRIVATE ws2_32 shell32)
  endif()

  add_executable(test_geometry_analysis tests/test_geometry_analysis.cpp)
  target_include_directories(test_geometry_analysis PRIVATE
    ${doctest_SOURCE_DIR} ${OpenCASCADE_INCLUDE_DIR})
  target_link_libraries(test_geometry_analysis PRIVATE chudware_doc chudware_geom_occt)
  set_target_properties(test_geometry_analysis PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_test(NAME geometry_analysis COMMAND test_geometry_analysis)
  set_tests_properties(geometry_analysis PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  add_executable(test_cam_extract tests/test_cam_extract.cpp)
  target_include_directories(test_cam_extract PRIVATE
    ${doctest_SOURCE_DIR} ${OpenCASCADE_INCLUDE_DIR})
  target_link_libraries(test_cam_extract PRIVATE chudware_doc chudware_geom_occt chudware_cam)
  set_target_properties(test_cam_extract PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_test(NAME cam_extract COMMAND test_cam_extract)
  set_tests_properties(cam_extract PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # The exploded-view planner alone: meshes in, a collision-free way apart out.
  add_executable(test_explode_plan tests/test_explode_plan.cpp doc/explode_plan.cpp)
  target_include_directories(test_explode_plan PRIVATE
    ${doctest_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(test_explode_plan PRIVATE Eigen3::Eigen chudware_doctest_main)
  set_target_properties(test_explode_plan PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_test(NAME explode_plan COMMAND test_explode_plan)

  add_executable(test_assembly_clearance tests/test_assembly_clearance.cpp)
  target_include_directories(test_assembly_clearance PRIVATE
    ${doctest_SOURCE_DIR} ${OpenCASCADE_INCLUDE_DIR})
  target_link_libraries(test_assembly_clearance PRIVATE chudware_geom_occt)
  set_target_properties(test_assembly_clearance PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_test(NAME assembly_clearance COMMAND test_assembly_clearance)
  set_tests_properties(assembly_clearance PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- geom/edge_analysis.cpp: exact signed dihedral + concave blend faces (eval_edge_analysis).
  # Pure geometry on synthetic L-brackets / boss-on-plate parts with exact answers.
  add_executable(test_edge_analysis tests/test_edge_analysis.cpp)
  target_include_directories(test_edge_analysis PRIVATE
    ${doctest_SOURCE_DIR} ${OpenCASCADE_INCLUDE_DIR})
  target_link_libraries(test_edge_analysis PRIVATE chudware_geom_occt)
  set_target_properties(test_edge_analysis PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_test(NAME edge_analysis COMMAND test_edge_analysis)
  set_tests_properties(edge_analysis PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- Op vocabulary registry lockstep (mega-8 OpVocab) -----------------------
  # Fails if someone adds an apply_one handler without updating op_registry, or
  # if unknown-op errors lose their closest-suggestion text.
  chudware_doc_test(op_registry chudware_ecad chudware_util)
  set_tests_properties(op_registry PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- Format-registry lockstep: doc_formats payload vs the frozen dump of the
  # retired Python engine's list_formats + detect_format. ---------------------------
  chudware_doc_test(formats_registry chudware_util chudware_source_paths)
  set_tests_properties(formats_registry PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- Siemens NX .prt import: detection, native lane on corpora/nx_fixtures ----
  chudware_doc_test(nx_import chudware_util)
  set_tests_properties(nx_import PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- sketch3d document layer: wire chaining, sweep spine/guide from a 3D
  # free-space sketch, and the sketch3d_health/drag session RPCs. --------------
  chudware_doc_test(sketch3d_doc)
  set_tests_properties(sketch3d_doc PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- Sketch-on-face DISPLAY fix (doc/session_sketch.cpp resolve_sketch_plane) -------
  # A sketch whose refs.plane is a kind=="face" selector must ENTER on that face:
  # doc_sketch_enter's plane_frame origin at the face offset, not SketchPlane::top()
  # (origin 0,0,0 — the reported display bug). Builds a box (rect sketch + extrude H)
  # via doc_apply_ops, adds a second sketch on a face selector targeting the top face,
  # and asserts the entered plane sits at z=H.
  chudware_doc_test(sketch_on_face)
  set_tests_properties(sketch_on_face PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- Circle rim drag-resize through the doc_sketch_drag RPC path -------------
  # The host drags a circle/arc rim via doc_sketch_enter -> doc_sketch_drag(".rim") ->
  # doc_sketch_drag_commit. Proves the rim handle resizes the radius AND that a failed
  # drag still returns entities (so the overlay is never wiped).
  chudware_doc_test(sketch_drag_rpc)
  set_tests_properties(sketch_drag_rpc PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- sketch completion suite (auto-coincident + sketch_health) ----------------
  # Auto-coincident closes touching-corner profiles (default on, rollback-safe on
  # conflict) and doc_sketch_health narrates closure / DOF free variables / advisory.
  # RPC-level (doc_new -> doc_apply_ops -> doc_sketch_auto_constrain / _health), headless.
  chudware_doc_test(sketch_autoconstrain)
  set_tests_properties(sketch_autoconstrain PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")
  # --- Convert Entities / external sketch references ---------------------------
  # Kernel: project_edges_to_plane (recon.cpp) — orthographic GeomProjLib projection then
  # classify (oblique circle -> ellipse, in-plane circle -> circle, perpendicular edge ->
  # point). Op: sketch_convert (session_sketch_ops.cpp) — the op both GUIs emit; was contracted in
  # doc_ops.md C53 but unimplemented (every Convert Entities click failed 'unsupported').
  chudware_doc_test(sketch_convert)
  set_tests_properties(sketch_convert PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- Sketch power-trim: over-trim + DOF-preservation regression -------------
  # Guards the "swasi_test" report: construction geometry must act as a trim boundary
  # (no over-trim past it) and trimming a free tip must re-anchor constraints onto the
  # surviving spans (preserve DOF) instead of dropping every ref to the entity.
  chudware_doc_test(sketch_trim)
  set_tests_properties(sketch_trim PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- 6-axis session regressions (2026-10-10): fix on a solved profile, centroid-only
  # region selectors, refused inert extrude params (sketch.cpp adopt_solved_coordinates /
  # nonconvergence_reason, validate.cpp unknown_feature_params, session_ops.cpp op path).
  chudware_doc_test(sixaxis_regressions)
  set_tests_properties(sixaxis_regressions PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- Simulation-study persistence + mutate RPCs (doc_sim_study_*) -----------
  # Exercises the full study lifecycle (add/edit/list/save+open/delete) on a blank
  # part. doc_new/doc_open compile the empty document through OCCT, so this is gated
  # under CHUDWARE_WITH_OCCT and links chudware_doc (which carries the OCCT toolkits via
  # chudware_geom_occt). No AICM loader needed — it asserts on the studies JSON directly.
  chudware_doc_test(studies)
  # Same OCCT DLL PATH prepend so the test can load TKernel et al.
  set_tests_properties(studies PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- On-request labelled views (task 03: doc_render_view / contact sheet) -----
  # Builds an asymmetric box session doc and renders named / parametric-angle / explicit-dir views
  # plus a multi-view contact sheet, asserting distinct cameras yield distinct PNGs and equivalent
  # specs are byte-identical. Links chudware_doc (OCCT toolkits via chudware_geom_occt).
  chudware_doc_test(render_view)
  # Same OCCT DLL PATH prepend so the test can load TKernel et al.
  set_tests_properties(render_view PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- Exact perspective camera (doc_render_view.camera_pose.v1) -----------------
  # Drives the C ABI: a hand-projected cube silhouette, the apparent-scale ratio only a
  # perspective camera can produce, frustum clipping, every named degeneracy refusal, and
  # pinned pre-change hashes proving the legacy orthographic specs stayed byte-identical.
  add_executable(test_render_camera
    tests/test_render_camera.cpp)
  target_include_directories(test_render_camera PRIVATE
    ${doctest_SOURCE_DIR})
  target_link_libraries(test_render_camera PRIVATE
    chudware chudware_miniz nlohmann_json::nlohmann_json)
  set_target_properties(test_render_camera PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_test(NAME render_camera COMMAND test_render_camera)
  set_tests_properties(render_camera PROPERTIES
    ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- ViewNet view metrics (doc_view_metrics) + doc_render_view section ---------------
  # Drives the C ABI on a holed box: facing/back faces, true visible area vs the analytic face
  # areas, principal-view normal entropy, edge silhouettes, section caps, and byte-identical
  # renders when no section is requested.
  add_executable(test_view_metrics
    tests/test_view_metrics.cpp)
  target_include_directories(test_view_metrics PRIVATE
    ${doctest_SOURCE_DIR})
  target_link_libraries(test_view_metrics PRIVATE
    chudware chudware_miniz nlohmann_json::nlohmann_json)
  set_target_properties(test_view_metrics PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_test(NAME view_metrics COMMAND test_view_metrics)
  set_tests_properties(view_metrics PROPERTIES
    ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- Per-body appearance (task 04: set_appearance op + AICM colour/material bake) ---
  # Ports the set_appearance op into the C++ core and bakes doc["appearances"] onto tessellated
  # bodies; the test drives the op end to end (doc field + both tess paths + .step+ round-trip).
  chudware_doc_test(appearance chudware_host_aicm_loader)
  # Same OCCT DLL PATH prepend so the test can load TKernel et al.
  set_tests_properties(appearance PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- Regular-polygon convenience entity (named ngons + generic sides:N) -------
  # Drives sketch_add_entity with named polygons (triangle..dodecagon) and {type:"polygon",sides:N}
  # through doc_apply_ops, asserting each expands to the right count of closed line segments. Links
  # chudware_doc (OCCT toolkits via chudware_geom_occt) since doc_new/doc_apply_ops compile the document.
  chudware_doc_test(polygon)
  # Same OCCT DLL PATH prepend so the test can load TKernel et al.
  set_tests_properties(polygon PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- Rectangle convenience entity (center+width/height and two-corner forms) ---
  # Drives sketch_add_entity with {type:"rectangle",...} through doc_apply_ops, asserting
  # it expands to 4 closed CCW lines, extrudes to the right area, and rejects malformed
  # input with a clear OpError. Mirrors test_polygon.
  chudware_doc_test(rectangle)
  set_tests_properties(rectangle PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- GD&T + custom-section drawing coverage (annot_draw + section modes) ------
  # Builds a real holed block, makes a drawing, adds every GD&T element + a half
  # section, and asserts the shared annotation compiler emits primitives, the section
  # produces faces + hatch, and the DXF export pools the GD&T strokes. chudware_doc carries
  # the OCCT toolkits via chudware_geom_occt.
  chudware_doc_test(drawing_gdt)
  set_tests_properties(drawing_gdt PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- Drawing provenance: every projected edge/arc in drawing_get names its model edge ---
  # (body ordinal, TopExp edge id, doc_query sid) via HLR data-edge provenance, including a
  # section's cut pieces. Four identical cross holes = four equal circles, told apart by sid.
  chudware_doc_test(drawing_provenance)
  set_tests_properties(drawing_provenance PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- A3: pattern feature compilers — linear_pattern / circular_pattern ------
  # core/doc/document_dress.cpp's pattern branches REPLICATE a referenced seed solid with
  # rigid transforms (geom/transform.cpp: translate_copy / rotate_copy) and FUSE the
  # copies into one body (the geometry-pattern strategy ported from the retired Python
  # engine, in the simplified id-ref model). The test round-trips a linear + a circular
  # pattern document through the GUI's AICM loader and asserts analytic,
  # OCCT-version-independent invariants (face counts, bbox, mesh volume). Same wiring as
  # test_document; chudware_doc carries the OCCT toolkits transitively via chudware_geom_occt.
  chudware_doc_test(pattern chudware_host_aicm_loader)
  # Same OCCT DLL PATH prepend so the test can load TKernel et al.
  set_tests_properties(pattern PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- A4: mirror feature compiler — reflect a body about a plane ------------
  # core/doc/document_dress.cpp's mirror branch reflects a referenced seed solid across a
  # plane (a FACE SELECTOR or an explicit plane_point/normal) via a mirror gp_Trsf
  # (geom/transform.cpp: mirror_copy) and either FUSES the reflection into the body
  # (merge:true, default) or keeps it as a separate body (merge:false). The test
  # round-trips an explicit-plane merge, a face-selector merge, and a no-merge
  # document through the GUI's AICM loader and asserts analytic,
  # OCCT-version-independent invariants (face counts, bbox, mesh volume). Same wiring
  # as test_pattern; chudware_doc carries the OCCT toolkits transitively via chudware_geom_occt.
  chudware_doc_test(mirror chudware_host_aicm_loader)
  # Same OCCT DLL PATH prepend so the test can load TKernel et al.
  set_tests_properties(mirror PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- geom/fit.cpp: least-squares cylinder fit (the mating-axis primitive behind
  # eval_fit_cylinder). Pure Eigen — no OCCT geometry is built — but it links
  # chudware_geom_occt because that is the library fit.cpp is compiled into.
  add_executable(test_fit
    tests/test_fit.cpp)
  target_include_directories(test_fit PRIVATE
    ${doctest_SOURCE_DIR})
  target_link_libraries(test_fit PRIVATE chudware_geom_occt chudware_geom)
  set_target_properties(test_fit PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_test(NAME fit COMMAND test_fit)
  # Same OCCT DLL PATH prepend so the test can load TKernel et al.
  set_tests_properties(fit PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- geom/wall_thickness.cpp: inscribed-sphere wall thickness (eval_thickness /
  # mesh_wall_thickness). Pure geometry on synthetic boxes with exact answers; links
  # chudware_geom_occt because that is the library wall_thickness.cpp is compiled into.
  add_executable(test_wall_thickness
    tests/test_wall_thickness.cpp)
  target_include_directories(test_wall_thickness PRIVATE
    ${doctest_SOURCE_DIR})
  target_link_libraries(test_wall_thickness PRIVATE chudware_geom_occt chudware_util)
  set_target_properties(test_wall_thickness PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_test(NAME wall_thickness COMMAND test_wall_thickness)
  set_tests_properties(wall_thickness PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- geom/joint_finder.cpp: the bolt or weld that belongs at a picked face or edge.
  add_executable(test_joint_finder tests/test_joint_finder.cpp)
  target_include_directories(test_joint_finder PRIVATE ${doctest_SOURCE_DIR})
  target_link_libraries(test_joint_finder PRIVATE chudware_geom_occt)
  set_target_properties(test_joint_finder PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_test(NAME joint_finder COMMAND test_joint_finder)
  set_tests_properties(joint_finder PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- B5: ctest coverage for eval_interference's B4 params (include_coincident /
  # min_clearance_mm), doc_eval_feature_overlap (B2 intra-part tool-solid overlap: boss_
  # swallowed/cut_overlap/dead_features), and doc_eval_compare (C1 shape-vs-shape match_pct
  # + residual_regions). Calls doc_new/doc_apply_ops/doc_eval_* directly on primitive box/
  # cylinder features and asserts on the returned JSON -- no host AICM loader needed (no
  # mesh parsing here, unlike test_document/test_mirror/test_hole), so this target skips
  # chudware_host_aicm_loader.
  chudware_doc_test(interference chudware_source_paths)
  # Same OCCT DLL PATH prepend so the test can load TKernel et al.
  set_tests_properties(interference PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- PLM graphical revision diff (doc_render_diff): asserts on the returned JSON AND on the
  # decoded PNG pixels (miniz inflate of encode_png_rgb's filter-none RGB), so the red/green
  # colour semantics and the lowered min_painted floor for a sparse changes_only render are
  # both proven. No host AICM loader needed, like test_interference.
  chudware_doc_test(render_diff chudware_miniz)
  # Same OCCT DLL PATH prepend so the test can load TKernel et al.
  set_tests_properties(render_diff PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- A5: hole feature compiler — drill simple/cbore/csink bores into a body ---
  # core/doc/document_dress.cpp's hole branch drills hole(s) at position(s) on a FACE-
  # SELECTOR-resolved planar face, building a cylinder/cbore/csink tool per position
  # (geom/hole.cpp: make_hole_tool), unioning them, and cutting the union from the
  # body — the SolidWorks Hole Wizard multi-position behaviour, simplified (no thread
  # tables / cosmetic threads / grid / sketch positions), ported from the retired
  # Python engine. The test round-trips four hole documents (simple-
  # through, cbore-through, csink-through, multi-position) through the GUI's AICM loader
  # and asserts analytic, OCCT-version-independent invariants
  # (face counts incl. the bore cylinder / csink cone, bbox, mesh volume). Same wiring
  # as test_mirror; chudware_doc carries the OCCT toolkits transitively via chudware_geom_occt.
  chudware_doc_test(hole chudware_host_aicm_loader)
  # Same OCCT DLL PATH prepend so the test can load TKernel et al.
  set_tests_properties(hole PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- Wave 2 milestone: the SELECTOR system — stable refs into B-rep topology --
  # core/doc/selectors.{h,cpp} turns picked topology into a geometric fingerprint
  # (kind/surf/centroid/axis/area/owner/hint) and re-resolves it against rebuilt
  # topology with the §3 scored best-match (margin rule refuses to guess on
  # symmetric ambiguity). The test has two groups: PURE resolution (hand-built
  # TopoInfo proving §3/§5 with hand-computed scores) and OCCT describers + an
  # end-to-end resolve that survives a dimension change. No host AICM loader
  # needed; links chudware_doc (carries selectors.cpp) + the OCCT kernel.
  add_executable(test_selectors
    tests/test_selectors.cpp)
  target_include_directories(test_selectors PRIVATE
    ${doctest_SOURCE_DIR}
    ${OpenCASCADE_INCLUDE_DIR})
  target_link_libraries(test_selectors PRIVATE
    chudware_doc chudware_geom_occt chudware_geom)
  set_target_properties(test_selectors PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_test(NAME selectors COMMAND test_selectors)
  # Same OCCT DLL PATH prepend so the test can load TKernel et al.
  set_tests_properties(selectors PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- A2: edge-selector pick resolution (doc/picks.cpp) ---------------------
  # core/doc/picks.cpp resolves edge selectors against a live B-rep body (the two-
  # stage describe_edges -> hint-fallback resolve -> nearest-unique-edge mapping ported
  # from the retired Python engine) so the fillet/chamfer compilers accept an EDGE
  # SELECTOR (not just the dir filter), and a dangling selector becomes a per-feature
  # error status. The test round-trips a fillet-by-selector document through the GUI's
  # AICM loader, exactly like test_document. Same wiring.
  chudware_doc_test(picks chudware_host_aicm_loader)
  # Same OCCT DLL PATH prepend so the test can load TKernel et al.
  set_tests_properties(picks PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # Ruled/fill/boundary surface ops must accept body-edge selectors (the
  # K_EDGE-well refs the ribbon emits), not just sketch refs. Drives compile_document
  # directly (no host loader needed — asserts on CompileResult status/body_count).
  chudware_doc_test(surfacing)
  set_tests_properties(surfacing PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- libchudware: the C ABI SHARED library (the host-integration seam) ---------
  # api/libchudware.{h,cpp} exposes a flat C ABI over the in-process kernel. The shared
  # library owns the native dispatcher and links the FEA mesh layer when Polyhedral-FEA is
  # enabled; geometry, sketch, and document RPCs remain buildable without it.
  # Build id (git describe) shared by libchudware (chudware_build_id export) and
  # chudware-hostd, so a matched-build engine + daemon report the SAME id (version
  # drain-replace). Seeded at configure time so the header always exists, then
  # REFRESHED at build time by the chudware_version_info target below — a
  # configure-time-only stamp goes stale on dev rebuilds and blinds the
  # daemon_bridge staleness check (mega-8 F7/F8 root cause).
  execute_process(COMMAND git describe --tags --always --dirty
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    OUTPUT_VARIABLE CHUDWARE_HOSTD_BUILD_ID
    OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
  if(NOT CHUDWARE_HOSTD_BUILD_ID)
    set(CHUDWARE_HOSTD_BUILD_ID "unknown")
  endif()
  configure_file(hostd/version_info.h.in ${CMAKE_CURRENT_BINARY_DIR}/hostd_gen/version_info.h @ONLY)
  add_custom_target(chudware_version_info
    COMMAND ${CMAKE_COMMAND}
            -DSRC_DIR=${CMAKE_CURRENT_SOURCE_DIR}
            -DOUT_HEADER=${CMAKE_CURRENT_BINARY_DIR}/hostd_gen/version_info.h
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/gen_version_info.cmake
    BYPRODUCTS ${CMAKE_CURRENT_BINARY_DIR}/hostd_gen/version_info.h
    COMMENT "Refreshing build id (git describe)")

  add_library(chudware SHARED
    api/libchudware.cpp
    api/build_id.cpp
    ecad/board3d.cpp)
  target_include_directories(chudware PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
  target_include_directories(chudware PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/hostd_gen)
  add_dependencies(chudware chudware_version_info)
  chudware_version_resource(chudware libchudware.dll "Chudware engine")
  if(TARGET chudware-shape-build-worker)
    add_dependencies(chudware chudware-shape-build-worker)
  endif()
  target_compile_definitions(chudware PRIVATE CHUDWARE_BUILD_DLL)
  target_link_libraries(chudware PRIVATE chudware_doc chudware_sim chudware_ecad chudware_cam chudware_agent chudware_parts chudware_sourcing chudware_firmware chudware_structural chudware_prof chudware_tolerance chudware_mechanical chudware_materials chudware_dfm chudware_piping chudware_hydraulic)
  target_link_libraries(chudware PRIVATE chudware_harness)
  if(CHUDWARE_WITH_OCCT)
    target_link_libraries(test_parts_place PRIVATE chudware)
    target_compile_definitions(test_parts_place PRIVATE CHUDWARE_PARTS_NATIVE_TESTS)
    target_link_libraries(test_parts_geometry PRIVATE chudware)
    target_compile_definitions(test_parts_geometry PRIVATE CHUDWARE_PARTS_NATIVE_TESTS)
  endif()
  if(CHUDWARE_WITH_POLYMESH)
    target_link_libraries(chudware PRIVATE chudware_mesh)
    target_compile_definitions(chudware PRIVATE CHUDWARE_WITH_POLYMESH)
    if(CHUDWARE_WITH_OCCT)
      add_executable(test_mesh_cancel tests/test_mesh_cancel.cpp)
      target_include_directories(test_mesh_cancel PRIVATE
        ${doctest_SOURCE_DIR} ${OpenCASCADE_INCLUDE_DIR})
      target_link_libraries(test_mesh_cancel PRIVATE chudware chudware_geom_occt)
      set_target_properties(test_mesh_cancel PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
      add_test(NAME mesh_cancel COMMAND test_mesh_cancel)
      set_tests_properties(mesh_cancel PROPERTIES
        PROCESSORS 2 ENVIRONMENT_MODIFICATION "${_fea_envmod}")
    endif()
  endif()
  # Ship a usable PDB next to libchudware.dll WITHOUT dropping optimization, so the sampling
  # profiler resolves OUR frames to real names (OCCT stays module-level — no OCCT PDBs).
  # /Z7, not /Zi: the linker's /DEBUG still writes the PDB, and ccache can cache the objects.
  if(COMMAND chudware_msvc_lto_large_link)
    chudware_msvc_lto_large_link(chudware)
  endif()
  if(MSVC)
    target_compile_options(chudware PRIVATE /Z7)
    target_link_options(chudware PRIVATE /DEBUG /OPT:REF /OPT:ICF)
  elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    # Keep default-visible symbols available to the sampling profiler's dladdr() lookup while
    # allowing the Release linker to discard unreachable function and data sections.
    target_link_options(chudware PRIVATE
      -Wl,--export-dynamic
      $<$<CONFIG:Release>:-Wl,--gc-sections>)
  elseif(APPLE AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    # Mach-O dylibs already export default-visible symbols; ld64 needs no executable-only
    # -export_dynamic flag, and dead stripping is confined to Release artifacts.
    target_link_options(chudware PRIVATE $<$<CONFIG:Release>:-Wl,-dead_strip>)
  endif()
  set_target_properties(chudware PROPERTIES
    OUTPUT_NAME libchudware   # Windows: libchudware.dll. With PREFIX "" below, Linux: libchudware.so
    PREFIX ""              # don't prepend the usual lib -> the host loads it as "libchudware.{dll,so}"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  # Stage the OCCT toolkit + 3rdparty DLLs next to libchudware (no-op on non-Windows: the
  # system loader resolves the .so dependencies).
  chudware_occt_copy_dlls(chudware)
  if(CHUDWARE_WITH_POLYMESH)
    # ONNX Runtime + the advisor model package beside libchudware. Upstream's own
    # polymesh_stage_onnxruntime stages nothing on Linux and no model anywhere, so a
    # packaged engine used to load with an unresolvable libonnxruntime.so and, if it got
    # that far, no model directory to read. hostd and the ctest binaries share this output
    # directory, so one staging serves every consumer in the tree.
    chudware_polymesh_stage_runtime(chudware)
  endif()
  if(CHUDWARE_WITH_LIB3MF)
    chudware_lib3mf_copy_dll(chudware)   # lib3mf.dll for the CppDynamic 3MF binding
  endif()
  if(CHUDWARE_WITH_OCL AND UNIX AND NOT APPLE)
    # libocl.so (OpenCAMLib) is linked, not dlopened: wherever libchudware.so is staged,
    # the loader finds it beside it.
    set_property(TARGET chudware APPEND PROPERTY BUILD_RPATH "$ORIGIN")
    set_property(TARGET chudware APPEND PROPERTY INSTALL_RPATH "$ORIGIN")
  endif()

  # --- chudware_probe: load libchudware the way the HOST will (dlopen / LoadLibrary) -
  # Links NEITHER the core static libs NOR OCCT — only nlohmann_json. It loads
  # libchudware, exercises ping + doc_compile_cpp + the unknown-method fallback signal,
  # and asserts a real box compile produced AICM bytes — validating the entire
  # runtime-load + dependency-discovery story before any host code changes.
  # platform_paths.cpp is compiled in rather than linked from chudware_util so the
  # probe keeps its "no core static libs" property — it is the loader smoke test.
  add_executable(chudware_probe api/chudware_probe.cpp util/platform_paths.cpp)
  target_include_directories(chudware_probe PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(chudware_probe PRIVATE nlohmann_json::nlohmann_json)
  set_target_properties(chudware_probe PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_dependencies(chudware_probe chudware)  # lib built (+ OCCT DLLs staged) before the probe runs
  add_test(NAME probe COMMAND chudware_probe)
  # Same OCCT DLL PATH prepend as the other OCCT tests, as a backup to the staged DLLs.
  set_tests_properties(probe PROPERTIES ENVIRONMENT_MODIFICATION "${_occt_envmod}")

  # --- chudware-hostd: the shared engine-host daemon -------------------------------
  # Owns the ONE libchudware instance and serves it to the GUI + every MCP process
  # over local IPC (unix socket / named pipe). Like chudware_probe it dlopens the
  # engine (via services/worker/cpp_core.cpp) rather than linking it, so the
  # daemon binary is tiny, engine-version-agnostic, and reuses the exact loader
  # every other consumer runs. See docs/reference/HOSTD.md.
  # (Build id header configured above, next to the chudware target — shared.)
  # Both platform backends are always listed; each file self-selects via
  # #ifdef _WIN32 / #ifndef _WIN32, so there is one source list to maintain.
  add_executable(chudware-hostd
    hostd/main.cpp
    hostd/build_info.cpp
    hostd/server.cpp
    hostd/worker_bridge.cpp           # lazy python worker for engine-unknown RPCs (web PLM/AI roles)
    hostd/child_supervisor.cpp        # POSIX: fork/PDEATHSIG/execvpe
    hostd/child_supervisor_win.cpp    # Windows: Job Objects, KILL_ON_JOB_CLOSE
    hostd/doc_registry.cpp
    hostd/file_watch.cpp
    hostd/autosave.cpp
    hostd/hostd_log.cpp
    # hostd/mfg_lane.cpp is compiled into chudware_manufacturing, not here, so the daemon
    # and test_mfg_lane share exactly one definition of the single-owner device lane.
    hostd/tray_icon.cpp               # optional status tray (Windows notification area / Linux AppIndicator)
    ${CMAKE_CURRENT_SOURCE_DIR}/../services/ipc/ipc_transport.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../services/ipc/ipc_transport_win.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../services/ipc/ipc_discovery.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../services/ipc/ipc_discovery_win.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../services/ipc/ipc_client.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../services/worker/cpp_core.cpp)
  target_include_directories(chudware-hostd PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR}/hostd_gen
    ${CHUDWARE_GENERATED_INCLUDE_DIR})   # api/chudware_version.h (product semver)
  # chudware_util: platform_paths (selfPath/pidAlive) + parent_death (the PDEATHSIG /
  # kqueue-babysitter guard child_supervisor.cpp and worker_bridge.cpp fork through).
  target_link_libraries(chudware-hostd PRIVATE
    nlohmann_json::nlohmann_json chudware_miniz chudware_manufacturing chudware_util)
  if(WIN32)
    # advapi32: pipe DACL (SetEntriesInAclW), token/SID (OpenProcessToken,
    # ConvertSidToStringSidW, CreateWellKnownSid). Everything else (named pipes,
    # Job Objects, CreateProcessW) is kernel32, linked by default. shell32/user32:
    # notification-area icon (Shell_NotifyIconW) and its message window + menu;
    # hostd.rc embeds the icon it shows. Disable at runtime with CHUDWARE_HOSTD_TRAY=0.
    target_sources(chudware-hostd PRIVATE hostd/hostd.rc)
    chudware_version_resource(chudware-hostd chudware-hostd.exe "Chudware engine service")
    target_link_libraries(chudware-hostd PRIVATE advapi32 shell32 user32)
  else()
    if(UNIX)
      find_library(CHUDWARE_TCMALLOC_MINIMAL_LIBRARY NAMES tcmalloc_minimal)
      if(CHUDWARE_TCMALLOC_MINIMAL_LIBRARY)
        target_link_libraries(chudware-hostd PRIVATE
          "$<$<CONFIG:Release>:${CHUDWARE_TCMALLOC_MINIMAL_LIBRARY}>")
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
          target_sources(chudware-hostd PRIVATE "$<$<CONFIG:Release>:hostd/tcmalloc_trim.cpp>")
          target_link_options(chudware-hostd PRIVATE
            "$<$<CONFIG:Release>:LINKER:--export-dynamic-symbol=malloc_trim>")
        endif()
        message(STATUS "chudware-hostd: Release tcmalloc_minimal enabled")
      else()
        message(STATUS "chudware-hostd: tcmalloc_minimal not found")
      endif()
    endif()
    # Optional system tray (libappindicator3). Disable at runtime with
    # CHUDWARE_HOSTD_TRAY=0, or at configure time by leaving the package missing.
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
      pkg_check_modules(APPINDICATOR QUIET appindicator3-0.1)
    endif()
    if(APPINDICATOR_FOUND)
      target_compile_definitions(chudware-hostd PRIVATE CHUDWARE_HOSTD_HAS_TRAY=1)
      target_include_directories(chudware-hostd PRIVATE ${APPINDICATOR_INCLUDE_DIRS})
      target_link_libraries(chudware-hostd PRIVATE ${APPINDICATOR_LIBRARIES})
      if(APPINDICATOR_CFLAGS_OTHER)
        target_compile_options(chudware-hostd PRIVATE ${APPINDICATOR_CFLAGS_OTHER})
      endif()
      message(STATUS "chudware-hostd: system tray enabled (appindicator3)")
    else()
      message(STATUS "chudware-hostd: system tray disabled (appindicator3 not found)")
    endif()
  endif()
  set_target_properties(chudware-hostd PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_dependencies(chudware-hostd chudware)  # engine staged before the daemon can serve it

  # Offline cell-ownership regressions over the real DocRegistry and native C ABI.
  # Keep internal C++ simulation checks in test_sim, not across the shared-library boundary.
  if(NOT WIN32)
    add_executable(test_hostd_cell_ownership
      ${CMAKE_CURRENT_SOURCE_DIR}/../host/tests/test_hostd_cell_ownership.cpp
      hostd/doc_registry.cpp
      hostd/hostd_log.cpp)
    target_include_directories(test_hostd_cell_ownership PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR} ${CHUDWARE_GENERATED_INCLUDE_DIR})
    target_link_libraries(test_hostd_cell_ownership PRIVATE
      chudware Threads::Threads nlohmann_json::nlohmann_json)
    set_target_properties(test_hostd_cell_ownership PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    add_test(NAME hostd_cell_ownership COMMAND test_hostd_cell_ownership)
  endif()

  # --- polymesh: the Polyhedral-FEA command-line driver ----------------------
  # ProvisionPolymesh adds the dependency EXCLUDE_FROM_ALL (Chudware consumes its static
  # libraries), which also excluded the `polymesh` CLI declared by apps/cli — so the
  # check|mesh|solve|diag|render driver, the only way to reproduce an FEA evidence packet
  # outside the engine, was never built or staged. Un-exclude exactly that ONE target
  # (apps/bench, apps/testlab, the GUI and polymesh's tests stay excluded/off) and put its
  # binary in the same bin/ directory as chudware-hostd and libchudware, which is where
  # every consumer already resolves engine artifacts. STEP input needs POLYMESH_WITH_OCC,
  # so this whole block lives inside the OCCT + CHUDWARE_WITH_POLYMESH gate.
  if(CHUDWARE_WITH_POLYMESH)
    if(NOT TARGET polymesh)
      message(FATAL_ERROR
        "[polymesh] the apps/cli `polymesh` target is missing — the provisioned source no "
        "longer declares it, so the staged CLI would silently disappear")
    endif()
    set_target_properties(polymesh PROPERTIES
      EXCLUDE_FROM_ALL FALSE
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    # ONNX Runtime + advisor model already land in this same bin/ via libchudware's own
    # staging (chudware_polymesh_stage_runtime(chudware)); POST_BUILD commands cannot be
    # attached to a target created in another directory, so the CLI only needs $ORIGIN.
    if(NOT WIN32)
      set_property(TARGET polymesh APPEND PROPERTY BUILD_RPATH "$ORIGIN")
      set_property(TARGET polymesh APPEND PROPERTY INSTALL_RPATH "$ORIGIN")
    endif()
    # build.sh builds named artifacts (bin/libchudware.so, bin/chudware-hostd) rather than
    # `all`, so the CLI rides the engine target it is provisioned alongside — a core build
    # can never leave a stale polymesh next to a fresh engine.
    add_dependencies(chudware polymesh)
  endif()
endif()

# hostd engine-call watchdog policy (hostd/engine_watchdog.h, header-only): which calls
# the short/long wall-clock ceilings may end, and that agent_*/omp_* turns are never
# capped. OCCT-free, so it runs in every config; doctest checks stay active under NDEBUG.
add_executable(test_engine_watchdog hostd/test_engine_watchdog.cpp)
target_include_directories(test_engine_watchdog PRIVATE ${doctest_SOURCE_DIR})
set_target_properties(test_engine_watchdog PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME engine_watchdog COMMAND test_engine_watchdog)

# hostd's per-connection outbox (hostd/conn_outbox.h) over the real local transport: a
# client that is not reading its events must not delay the client whose edit caused them.
add_executable(test_hostd_conn_outbox tests/test_hostd_conn_outbox.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/../services/ipc/ipc_transport.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/../services/ipc/ipc_transport_win.cpp)
target_include_directories(test_hostd_conn_outbox PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_hostd_conn_outbox PRIVATE Threads::Threads)
if(WIN32)
  target_compile_definitions(test_hostd_conn_outbox PRIVATE _WIN32_WINNT=0x0A00)
  target_link_libraries(test_hostd_conn_outbox PRIVATE advapi32)
endif()
set_target_properties(test_hostd_conn_outbox PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME hostd_conn_outbox COMMAND test_hostd_conn_outbox)
set_tests_properties(hostd_conn_outbox PROPERTIES TIMEOUT 120)

# hostd's turn registry (hostd/turn_streams.h): re-attach after a dropped connection,
# bounded replay, and stopping a turn nobody re-attached to. No engine or daemon process.
add_executable(test_hostd_turn_streams tests/test_hostd_turn_streams.cpp)
target_include_directories(test_hostd_turn_streams PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_hostd_turn_streams PRIVATE Threads::Threads nlohmann_json::nlohmann_json)
set_target_properties(test_hostd_turn_streams PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME hostd_turn_streams COMMAND test_hostd_turn_streams)

# A client waits for the hostd it started and starts no second one; the test program is the
# stand-in hostd, which production clients refuse.
if(CHUDWARE_DEVELOPER_BUILD)
  add_executable(test_hostd_slow_start tests/test_hostd_slow_start.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../services/ipc/ipc_transport.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../services/ipc/ipc_transport_win.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../services/ipc/ipc_discovery.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../services/ipc/ipc_discovery_win.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../services/ipc/ipc_client.cpp)
  target_compile_definitions(test_hostd_slow_start PRIVATE CHUDWARE_DEVELOPER_BUILD=1)
  target_link_libraries(test_hostd_slow_start PRIVATE nlohmann_json::nlohmann_json chudware_util)
  if(WIN32)
    target_link_libraries(test_hostd_slow_start PRIVATE advapi32)
  endif()
  set_target_properties(test_hostd_slow_start PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_test(NAME hostd_slow_start COMMAND test_hostd_slow_start)
  set_tests_properties(hostd_slow_start PROPERTIES TIMEOUT 120)
endif()

# What a crashed worker leaves behind; the driver includes worker_bridge.cpp and is its own worker.
if(UNIX)
  add_executable(test_hostd_worker_bridge_posix
    tests/test_hostd_worker_bridge_posix.cpp util/platform_paths.cpp util/resource_governor.cpp
    util/parent_death.cpp)
  target_include_directories(test_hostd_worker_bridge_posix PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_compile_definitions(test_hostd_worker_bridge_posix PRIVATE CHUDWARE_DEVELOPER_BUILD=1)
  target_link_libraries(test_hostd_worker_bridge_posix PRIVATE
    Threads::Threads nlohmann_json::nlohmann_json ${CMAKE_DL_LIBS})
  set_target_properties(test_hostd_worker_bridge_posix PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_test(NAME hostd_worker_bridge_posix COMMAND test_hostd_worker_bridge_posix)
endif()

# Exercise the production Windows worker bridge with owned native child processes.
# The driver includes worker_bridge.cpp; its integrity/log replacements are test-local.
if(WIN32)
  add_executable(test_hostd_worker_bridge_win
    tests/test_hostd_worker_bridge_win.cpp util/platform_paths.cpp util/resource_governor.cpp)
  target_include_directories(test_hostd_worker_bridge_win PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_compile_definitions(test_hostd_worker_bridge_win PRIVATE
    CHUDWARE_DEVELOPER_BUILD=1 _WIN32_WINNT=0x0A00)
  target_link_libraries(test_hostd_worker_bridge_win PRIVATE nlohmann_json::nlohmann_json advapi32 psapi)
  set_target_properties(test_hostd_worker_bridge_win PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_test(NAME hostd_worker_bridge_windows COMMAND test_hostd_worker_bridge_win)

  # The agent child supervisor, with the test program as the agent.
  add_executable(test_hostd_child_supervisor_win
    tests/test_hostd_child_supervisor_win.cpp util/platform_paths.cpp)
  target_include_directories(test_hostd_child_supervisor_win PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR} ${doctest_SOURCE_DIR})
  target_compile_definitions(test_hostd_child_supervisor_win PRIVATE _WIN32_WINNT=0x0A00)
  target_link_libraries(test_hostd_child_supervisor_win PRIVATE nlohmann_json::nlohmann_json advapi32)
  set_target_properties(test_hostd_child_supervisor_win PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_test(NAME hostd_child_supervisor_windows COMMAND test_hostd_child_supervisor_win)

  add_executable(test_ipc_transport_win tests/test_ipc_transport_win.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../services/ipc/ipc_transport_win.cpp)
  target_compile_definitions(test_ipc_transport_win PRIVATE _WIN32_WINNT=0x0A00)
  target_link_libraries(test_ipc_transport_win PRIVATE advapi32)
  set_target_properties(test_ipc_transport_win PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_test(NAME ipc_transport_windows COMMAND test_ipc_transport_win)
  set_tests_properties(ipc_transport_windows PROPERTIES TIMEOUT 60)
endif()

# === 3D assembly mate solver (ported from the retired Python mate_solver) =====
# Standalone, OCCT-free: rigid-component placement over the shared solver core
# (chudware_solver) + Eigen + json. Mirrors the sketch lib/cli shape.
add_library(chudware_mate STATIC
  mate/mate.cpp
  # numpy_rng.cpp is a standalone (stdlib-only) bit-exact clone of numpy's
  # default_rng().standard_normal(); the antipodal-escape restart in mate.cpp draws from it
  # so the C++ random restarts land on the SAME points as the retired Python solver. Compiled in
  # directly (not via chudware_sim) to keep chudware_mate OCCT-/sim-free.
  sim/numpy_rng.cpp)
target_include_directories(chudware_mate PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(chudware_mate PUBLIC chudware_solver Eigen3::Eigen nlohmann_json::nlohmann_json)

# mate_cli (manual debugging CLI; no test or script drives it). Reads the
# {components, mates, resolved_geometry, warm?, drag?} fixture from argv[1] (or
# stdin if "-") and prints the solve_mates result as one JSON line.
add_executable(mate_cli
  mate/mate_cli.cpp)
target_link_libraries(mate_cli PRIVATE chudware_mate)
set_target_properties(mate_cli PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

# Optional doctest smoke for the mate solver (rotation round-trips + the peg-in-hole
# scenario). Only built when doctest is available.
if(TARGET test_nsolve)
  add_executable(test_mate
    tests/test_mate.cpp)
  target_include_directories(test_mate PRIVATE ${doctest_SOURCE_DIR})
  target_link_libraries(test_mate PRIVATE chudware_mate)
  set_target_properties(test_mate PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_test(NAME mate COMMAND test_mate)

  # Smoke-load every core/mate/corpus/*.json fixture through solve_mates_json (schema +
  # spot checks: peg-in-hole DOF, chain convergence, over-defined/redundant/suppressed).
  add_executable(test_mate_corpus
    tests/test_mate_corpus.cpp)
  target_link_libraries(test_mate_corpus PRIVATE chudware_mate chudware_source_paths chudware_doctest_main)
  set_target_properties(test_mate_corpus PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  # Run outside the compilation directory to catch fixture lookups that
  # assume __FILE__ is absolute when ccache has made it relative.
  add_test(NAME mate_corpus COMMAND test_mate_corpus
    WORKING_DIRECTORY "$<TARGET_FILE_DIR:test_mate_corpus>")

  # Release cross-platform parity corpus: compile the same 12 canonical documents on every
  # native architecture, then emit a JSON dump for scripts/platform_parity.py. The target
  # remains registered without the FEA mesher and returns CTest's named skip code (77).
  if(CHUDWARE_WITH_OCCT)
    add_executable(test_platform_parity tests/test_platform_parity.cpp)
    target_compile_features(test_platform_parity PRIVATE cxx_std_20)
    target_include_directories(test_platform_parity PRIVATE
      ${doctest_SOURCE_DIR}
      ${OpenCASCADE_INCLUDE_DIR})
    target_link_libraries(test_platform_parity PRIVATE
      chudware_doc chudware_geom_occt chudware_sketch chudware_geom chudware_mate
      chudware_host_aicm_loader chudware_source_paths)
    if(CHUDWARE_WITH_POLYMESH)
      target_link_libraries(test_platform_parity PRIVATE chudware_mesh)
      target_compile_definitions(test_platform_parity PRIVATE CHUDWARE_WITH_POLYMESH)
    endif()
    set_target_properties(test_platform_parity PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    add_test(NAME platform_parity COMMAND test_platform_parity)
    if(CHUDWARE_WITH_POLYMESH)
      set_tests_properties(platform_parity PROPERTIES
        RUN_SERIAL TRUE
        SKIP_RETURN_CODE 77
        ENVIRONMENT_MODIFICATION "${_fea_envmod}")
    else()
      set_tests_properties(platform_parity PROPERTIES
        SKIP_RETURN_CODE 77
        ENVIRONMENT_MODIFICATION "${_occt_envmod}")
    endif()
  endif()

  # A production build runs fillets only in a shape-build worker verified against the signed
  # install manifest, which a build tree does not have, and reads imported STEP, IGES and BREP
  # files only there too. These fillet-building and importing tests run in developer builds (the
  # gates); a release build reports them as disabled, and the release rounds an edge and imports
  # a file with each finished package instead (packaging/smoke_sidecars.py and
  # packaging/linux/smoke_cold_start.py).
  if(NOT CHUDWARE_DEVELOPER_BUILD)
    foreach(_needs_worker ops document appearance picks platform_parity foreign_shapes
            import_roundtrip export_assembly insert_component interference mesh_reference
            simulate_motion cam_extract parts_place formats_registry)
      if(TEST ${_needs_worker})
        set_tests_properties(${_needs_worker} PROPERTIES DISABLED TRUE)
      endif()
    endforeach()
  endif()

  # Motion inverse dynamics: OCCT-free analytic V&V — pendulum + slider-crank
  # joint-reaction cross-checks against closed-form mechanics on synthetic trajectories.
  add_executable(test_motion_dynamics
    tests/test_motion_dynamics.cpp
    doc/motion_dynamics.cpp)
  target_include_directories(test_motion_dynamics PRIVATE
    ${doctest_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(test_motion_dynamics PRIVATE chudware_mate)
  set_target_properties(test_motion_dynamics PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_test(NAME motion_dynamics COMMAND test_motion_dynamics)
endif()

# Manufacturing gateway foundation and pure Grbl codec. This library deliberately contains no
# transport implementation or physical execute path.
add_library(chudware_manufacturing STATIC
  device/grbl_protocol.cpp
  device/grbl_adapter.cpp
  device/emulator_transport.cpp
  manufacturing/journal.cpp
  manufacturing/result_registry.cpp
  manufacturing/invalidation.cpp
  manufacturing/tier0.cpp
  manufacturing/policy.cpp
  manufacturing/gates.cpp
  manufacturing/approval.cpp
  manufacturing/lease.cpp
  manufacturing/arbiter.cpp
  hostd/mfg_lane.cpp                # single-owner device lane behind the mfg_* RPCs
  # Real transports. Deny-by-default: every open is gated by the commissioning allowlist.
  ${CMAKE_CURRENT_SOURCE_DIR}/../services/manufacturing/gateway/device_allowlist.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/../services/manufacturing/gateway/transport_serial.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/../services/manufacturing/gateway/transport_tcp.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/../services/manufacturing/gateway/transport_ws.cpp)
target_compile_features(chudware_manufacturing PUBLIC cxx_std_20)
target_include_directories(chudware_manufacturing PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../services)
find_package(Threads REQUIRED)
target_link_libraries(chudware_manufacturing PUBLIC
  nlohmann_json::nlohmann_json Threads::Threads)
if(WIN32)
  target_link_libraries(chudware_manufacturing PUBLIC ws2_32)
endif()

add_executable(test_mfg_foundation tests/test_mfg_foundation.cpp)
target_include_directories(test_mfg_foundation PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_mfg_foundation PRIVATE chudware_manufacturing)
set_target_properties(test_mfg_foundation PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_mfg_foundation COMMAND test_mfg_foundation)

add_executable(test_grbl_protocol tests/test_grbl_protocol.cpp)
target_link_libraries(test_grbl_protocol PRIVATE chudware_manufacturing chudware_source_paths chudware_doctest_main)
set_target_properties(test_grbl_protocol PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_grbl_protocol COMMAND test_grbl_protocol)

# Deterministic engineering twin: integer-tick only, links the SHARED Grbl codec so program
# semantics cannot drift from the real device lane. Produces no execute-side authorization.
add_library(chudware_twin STATIC twin/twin.cpp)
target_compile_features(chudware_twin PUBLIC cxx_std_20)
target_link_libraries(chudware_twin PUBLIC chudware_manufacturing)

# Additive authoring / durable model. No transport, no upload, no start/pause/cancel.
add_library(chudware_print STATIC print/model.cpp)
target_compile_features(chudware_print PUBLIC cxx_std_20)
target_link_libraries(chudware_print PUBLIC chudware_manufacturing)

foreach(_mfg_test test_device_lane test_mfg_authorization test_twin test_print_model
                  test_mfg_lane test_transport_serial test_transport_net)
  add_executable(${_mfg_test} tests/${_mfg_test}.cpp)
  target_include_directories(${_mfg_test} PRIVATE ${doctest_SOURCE_DIR})
  set_target_properties(${_mfg_test} PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_test(NAME ${_mfg_test} COMMAND ${_mfg_test})
endforeach()
target_link_libraries(test_device_lane PRIVATE chudware_manufacturing chudware_source_paths chudware_doctest_main)
target_link_libraries(test_mfg_authorization PRIVATE chudware_manufacturing)
target_link_libraries(test_twin PRIVATE chudware_twin chudware_source_paths)
target_link_libraries(test_print_model PRIVATE chudware_print)
target_link_libraries(test_mfg_lane PRIVATE chudware_manufacturing)
target_link_libraries(test_transport_serial PRIVATE chudware_manufacturing)
target_link_libraries(test_transport_net PRIVATE chudware_manufacturing)

# Turning + laser/plasma/waterjet process models. Reads the checked-in fixtures directly.
add_executable(test_cam_processes tests/test_cam_processes.cpp)
target_link_libraries(test_cam_processes PRIVATE chudware_cam chudware_source_paths chudware_doctest_main)
set_target_properties(test_cam_processes PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME cam_processes COMMAND test_cam_processes)

# ── Unilateral (frictionless) contact FEA ───────────────────────────────────────
# sim/fea_contact.cpp is the mesh-topology half of contact: boundary faces -> surface
# normals/areas -> candidate pairs across a gap, consumed by fea_run's contact study and
# by fea_static_solve_contact's active-set loop. Appended as target_sources so the
# chudware_sim source list above is untouched.
target_sources(chudware_sim PRIVATE sim/fea_contact.cpp)
# sim/fea_contact_faces.cpp finds where a line from one body meets the mesh faces of another.
target_sources(chudware_sim PRIVATE sim/fea_contact_faces.cpp)
# sim/fea_friction.cpp finds which touching pairs stick and which slide, when a study has friction.
target_sources(chudware_sim PRIVATE sim/fea_friction.cpp)
# sim/fea_bolts.cpp puts preloaded bolts into that study, sized by the calculators' own
# thread and grade tables so the two cannot disagree about a bolt.
target_sources(chudware_sim PRIVATE sim/fea_bolts.cpp sim/fea_welds.cpp sim/weld_fatigue.cpp sim/flow_zone.cpp sim/fea_vibration.cpp
  sim/facing_wrinkling.cpp sim/fixed_face_stress.cpp sim/shaken_directions.cpp sim/shaken_joint.cpp sim/shaken_welds.cpp sim/stress_path.cpp sim/support_forces.cpp)
target_link_libraries(chudware_sim PRIVATE chudware_mechanical)
# sim/fea_selection.cpp is the BC-selection half: does one fixture/load selector's
# resolved node set span a declared contact pair? It lives in chudware_sim (not with
# its fea_run call site in chudware_mesh) so the contact gates can exercise the
# refusal without OCCT or the mesher.
target_sources(chudware_sim PRIVATE sim/fea_selection.cpp)

# Contact gates (OCCT-/mesher-free inline structured meshes, so it links only
# chudware_sim like test_tet10):
#   (a) two stacked boxes with a real gap, pressed together -> the gap closes, the base
#       reaction equals the applied load, and the travel is gap + elastic compression;
#   (b) the SAME model loaded the other way -> the active set empties and the run is
#       REFUSED as a mechanism instead of reporting a rigid-body "solution";
#   (c) a pin in a clearance bore loaded transversely -> contact is active on ONE side
#       only and the reaction balances;
#   (d) a fixture whose cylinder filter reaches across the clearance and captures BOTH
#       bores -> refused by selection_spans_contact naming both bodies; the same
#       fixture at a tolerance below the clearance holds one body and solves.
add_executable(test_fea_contact tests/test_fea_contact.cpp)
target_include_directories(test_fea_contact PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_fea_contact PRIVATE chudware_sim)
if(CHUDWARE_WITH_CHOLMOD AND CHOLMOD_INCLUDE_DIR AND CHOLMOD_LIBRARY)
  target_compile_definitions(test_fea_contact PRIVATE CHUDWARE_WITH_CHOLMOD)
endif()
set_target_properties(test_fea_contact PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME fea_contact COMMAND test_fea_contact)

# 3D orthotropic solids and cohesive interfaces.
add_executable(test_fea_composite tests/test_fea_composite.cpp)
target_include_directories(test_fea_composite PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_fea_composite PRIVATE chudware_sim)
set_target_properties(test_fea_composite PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME fea_composite COMMAND test_fea_composite)
set_tests_properties(fea_composite PROPERTIES
  ENVIRONMENT "CHUDWARE_MATERIALS_REGISTRY=${CMAKE_CURRENT_SOURCE_DIR}/data/materials/registry.json")

# ── Small-strain J2 plasticity (elastic-plastic statics and contact) ────────────
# The material law that lets a bearing edge redistribute: radial return at every
# Gauss point with a consistent tangent, under an incremental Newton-Raphson load
# ladder, with the contact active-set loop running INSIDE each load increment.
# Gates (OCCT-/mesher-free inline meshes, so it links only chudware_sim):
#   (a) an axial bar past yield reproduces the BILINEAR closed form — stress = F/A
#       to 0.5 %, equivalent plastic strain (F/A - Y)/H to 1 %;
#   (b) the same bar PERFECTLY plastic at 1.2x its limit load is REFUSED as a
#       collapse mechanism at a load fraction equal to the limit load, with no
#       stress field offered; below the limit it converges;
#   (c) pin-on-edge bearing (test_fea_contact's pin-in-a-clearance-bore geometry),
#       elastic vs plastic on the same mesh and load -> the plastic patch grows
#       >= 3x and the mean pressure falls to about yield;
#   (d) the converged answer is stable in the load-increment count (4 vs 16).
add_executable(test_fea_plastic tests/test_fea_plastic.cpp)
target_include_directories(test_fea_plastic PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_fea_plastic PRIVATE chudware_sim)
set_target_properties(test_fea_plastic PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME fea_plastic COMMAND test_fea_plastic)

# Native initial-stress linear buckling, sharing static quadrature and modal eigen ladder.
target_sources(chudware_sim PRIVATE sim/fea_buckling.cpp sim/buckling_design.cpp)
add_executable(test_fea_buckling tests/test_fea_buckling.cpp)
target_include_directories(test_fea_buckling PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_fea_buckling PRIVATE chudware_sim)
set_target_properties(test_fea_buckling PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME fea_buckling COMMAND test_fea_buckling)

# The standalone contact solver also builds without OCCT or the mesher.
# Exercise the full mixed-interface study whenever its implementation is built.
if(TARGET chudware_mesh)
  target_link_libraries(test_fea_contact PRIVATE chudware_mesh)
  target_compile_definitions(test_fea_contact PRIVATE CHUDWARE_WITH_POLYMESH)
endif()

# Topology problem geometry, boundary validation and design-variable mappings.
target_sources(chudware_sim PRIVATE
  sim/topopt_model.cpp
  sim/topopt_thermal.cpp
  sim/topopt_elastic.cpp
  sim/topopt_spectral.cpp
  sim/topopt_surface.cpp
  sim/topopt_flow.cpp
  sim/topopt_cht.cpp
  sim/topopt_thermomechanical.cpp
  sim/topopt_multiphysics.cpp
  sim/topopt_optimizer.cpp
  sim/topopt_manufacturing.cpp)
target_link_libraries(chudware_sim PUBLIC chudware_aicm)
add_executable(test_topopt_model tests/test_topopt_model.cpp)
target_include_directories(test_topopt_model PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_topopt_model PRIVATE chudware_sim)
set_target_properties(test_topopt_model PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME topopt_model COMMAND test_topopt_model)

add_executable(test_topopt_thermal tests/test_topopt_thermal.cpp)
target_include_directories(test_topopt_thermal PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_topopt_thermal PRIVATE chudware_sim)
set_target_properties(test_topopt_thermal PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME topopt_thermal COMMAND test_topopt_thermal)

add_executable(test_topopt_elastic tests/test_topopt_elastic.cpp)
target_include_directories(test_topopt_elastic PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_topopt_elastic PRIVATE chudware_sim)
set_target_properties(test_topopt_elastic PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME topopt_elastic COMMAND test_topopt_elastic)

add_executable(test_topopt_spectral tests/test_topopt_spectral.cpp)
target_include_directories(test_topopt_spectral PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_topopt_spectral PRIVATE chudware_sim)
set_target_properties(test_topopt_spectral PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME topopt_spectral COMMAND test_topopt_spectral)

add_executable(test_topopt_surface tests/test_topopt_surface.cpp)
target_include_directories(test_topopt_surface PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_topopt_surface PRIVATE chudware_sim chudware_host_aicm_loader)
set_target_properties(test_topopt_surface PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME topopt_surface COMMAND test_topopt_surface)

add_executable(test_topopt_flow tests/test_topopt_flow.cpp)
target_include_directories(test_topopt_flow PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_topopt_flow PRIVATE chudware_sim)
set_target_properties(test_topopt_flow PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME topopt_flow COMMAND test_topopt_flow)

add_executable(test_topopt_cht tests/test_topopt_cht.cpp)
target_include_directories(test_topopt_cht PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_topopt_cht PRIVATE chudware_sim)
set_target_properties(test_topopt_cht PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME topopt_cht COMMAND test_topopt_cht)

add_executable(test_topopt_thermomechanical tests/test_topopt_thermomechanical.cpp)
target_include_directories(test_topopt_thermomechanical PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_topopt_thermomechanical PRIVATE chudware_sim)
set_target_properties(test_topopt_thermomechanical PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME topopt_thermomechanical COMMAND test_topopt_thermomechanical)

add_executable(test_topopt_multiphysics tests/test_topopt_multiphysics.cpp)
target_include_directories(test_topopt_multiphysics PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_topopt_multiphysics PRIVATE chudware_sim)
set_target_properties(test_topopt_multiphysics PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME topopt_multiphysics COMMAND test_topopt_multiphysics)

add_executable(test_topopt_optimizer tests/test_topopt_optimizer.cpp)
target_include_directories(test_topopt_optimizer PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_topopt_optimizer PRIVATE chudware_sim)
set_target_properties(test_topopt_optimizer PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME topopt_optimizer COMMAND test_topopt_optimizer)

if(TARGET chudware_mesh)
  target_sources(chudware_mesh PRIVATE
    sim/topopt_run.cpp
    sim/topopt_reanalysis.cpp)
  add_executable(test_topopt_run tests/test_topopt_run.cpp)
  target_include_directories(test_topopt_run PRIVATE ${doctest_SOURCE_DIR})
  target_compile_features(test_topopt_run PRIVATE cxx_std_20)
  target_link_libraries(test_topopt_run PRIVATE chudware_mesh)
  set_target_properties(test_topopt_run PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_test(NAME topopt_run COMMAND test_topopt_run)

  add_executable(test_fea_prepare tests/test_fea_prepare.cpp)
  target_include_directories(test_fea_prepare PRIVATE ${doctest_SOURCE_DIR})
  target_link_libraries(test_fea_prepare PRIVATE chudware_mesh)
  set_target_properties(test_fea_prepare PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_test(NAME fea_prepare COMMAND test_fea_prepare)
endif()

# Standalone performance drivers: no daemon, project files, or online providers.
add_executable(lbm_profile tools/lbm_profile.cpp)
target_link_libraries(lbm_profile PRIVATE chudware_sim)
set_target_properties(lbm_profile PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

add_executable(tunnel_study tools/tunnel_study.cpp)
target_link_libraries(tunnel_study PRIVATE chudware_sim)
set_target_properties(tunnel_study PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

add_executable(ecad_profile tools/ecad_profile.cpp)
target_link_libraries(ecad_profile PRIVATE chudware_ecad)
set_target_properties(ecad_profile PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

add_executable(hash_profile tools/hash_profile.cpp)
target_link_libraries(hash_profile PRIVATE chudware_util)
set_target_properties(hash_profile PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

add_executable(test_sha256 tests/test_sha256.cpp)
target_include_directories(test_sha256 PRIVATE ${doctest_SOURCE_DIR})
target_link_libraries(test_sha256 PRIVATE chudware_util)
set_target_properties(test_sha256 PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME sha256 COMMAND test_sha256)

# The emulated ARM suite still registers every portable core test. Explicit
# native TIMEOUT values override ctest's default: allow eightfold emulation
# overhead, capped at two hours, without changing any native test allowance.
if(CMAKE_CROSSCOMPILING AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
   CMAKE_SYSTEM_PROCESSOR STREQUAL "aarch64")
  get_property(_chudware_arm_tests DIRECTORY PROPERTY TESTS)
  foreach(_test IN LISTS _chudware_arm_tests)
    get_property(_timeout TEST "${_test}" PROPERTY TIMEOUT)
    if(_timeout)
      math(EXPR _timeout "${_timeout} * 8")
      if(_timeout GREATER 7200)
        set(_timeout 7200)
      endif()
      set_tests_properties("${_test}" PROPERTIES TIMEOUT "${_timeout}")
    endif()
  endforeach()
endif()

# Static document consumers need the same geometry runtime as the shared engine.
# The worker links chudware_doc, so the dependency belongs on consumers, not that archive.
if(TARGET chudware-shape-build-worker)
  get_property(_shape_runtime_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
  foreach(_target IN LISTS _shape_runtime_targets)
    if(_target STREQUAL "chudware-shape-build-worker")
      continue()
    endif()
    get_target_property(_type "${_target}" TYPE)
    if(_type STREQUAL "EXECUTABLE")
      get_target_property(_links "${_target}" LINK_LIBRARIES)
      if(_target STREQUAL "test_ops" OR "chudware_doc" IN_LIST _links)
        add_dependencies("${_target}" chudware-shape-build-worker)
      endif()
    endif()
  endforeach()
endif()

# Windows: UTF-8 as the code page of every program defined above.
include(${CMAKE_CURRENT_SOURCE_DIR}/../cmake/ChudwareUtf8Manifest.cmake)
if(CHUDWARE_WITH_OCCT AND CHUDWARE_WITH_POLYMESH)
  chudware_apply_utf8_manifest(polymesh)
else()
  chudware_apply_utf8_manifest()
endif()
chudware_add_utf8_manifest_test(utf8_manifest chudware-hostd chudware-shape-build-worker polymesh)

# Label registered tests and expose suite-specific build targets.
include(${CMAKE_CURRENT_SOURCE_DIR}/../cmake/ChudwareTestSuites.cmake)
chudware_apply_test_suites(core)

# Everything a Windows release takes from core: the engine and the DLLs beside it,
# the daemon and the geometry worker. release.yml builds only this target, because in
# an LTO build every test program is a link-time code generation link of its own
# (about 45 minutes on the release runner) and the Windows gate runs those tests.
set(_chudware_shipped_targets chudware chudware-hostd chudware-shape-build-worker chudware_3dm chudware_ocl polymesh)
add_custom_target(chudware_release_programs)
foreach(_chudware_shipped ${_chudware_shipped_targets})
  if(TARGET ${_chudware_shipped})
    add_dependencies(chudware_release_programs ${_chudware_shipped})
  endif()
endforeach()

# The Linux release also builds and runs the tests. Optimizing the engine again for each
# of about 180 test programs took 20 minutes, so they link its ordinary machine code
# (-ffat-lto-objects above). What ships is still linked with LTO.
if(CMAKE_INTERPROCEDURAL_OPTIMIZATION AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  get_property(_chudware_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
  foreach(_target IN LISTS _chudware_targets)
    get_target_property(_type "${_target}" TYPE)
    if(_type STREQUAL "EXECUTABLE" AND NOT _target IN_LIST _chudware_shipped_targets)
      set_property(TARGET "${_target}" PROPERTY INTERPROCEDURAL_OPTIMIZATION OFF)
      target_link_options("${_target}" PRIVATE -fno-lto)
    endif()
  endforeach()
endif()
