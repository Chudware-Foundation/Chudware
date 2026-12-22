# host/cmake/cef.cmake — wire the CEF off-screen browser backend into Chudware.
#
# Included ONLY when CHUDWARE_ENABLE_CEF=ON (see host/CMakeLists.txt). Follows the
# canonical CEF binary-distribution integration (cefsimple pattern): find the
# SDK, build libcef_dll_wrapper from source, add the libcef_lib logical target,
# compile the cef/ backend into Chudware + the subprocess helper, and stage the
# CEF runtime (libcef.so + *.pak + locales + helper) next to the binary.
#
#   cmake -S host -B host/build-cef -DCHUDWARE_ENABLE_CEF=ON \
#         -DCEF_ROOT=extern/cef/cef_binary_..._linux64_minimal
#
# CEF_ROOT defaults to the checked-out SDK under extern/cef if unset (the newest one).
#
# On Windows a program that uses CEF's sandbox is two files: its code in <name>.dll, and
# <name>.exe, a copy of CEF's bootstrap program that loads it (docs/design/cef_webview.md).

if(NOT DEFINED CEF_ROOT OR CEF_ROOT STREQUAL "")
  file(GLOB _cef_candidates "${CMAKE_CURRENT_SOURCE_DIR}/../extern/cef/cef_binary_*")
  if(_cef_candidates)
    list(SORT _cef_candidates COMPARE NATURAL ORDER DESCENDING)
    list(GET _cef_candidates 0 CEF_ROOT)
  endif()
endif()
if(NOT CEF_ROOT OR NOT EXISTS "${CEF_ROOT}")
  message(FATAL_ERROR
    "CHUDWARE_ENABLE_CEF=ON but no CEF SDK found. Download a CEF binary distribution "
    "into extern/cef/ (scripts/fetch_cef_windows.ps1, scripts/fetch_cef_posix.sh) or pass "
    "-DCEF_ROOT=<dir>. "
    "See docs/design/cef_webview.md.")
endif()
# CEF's cmake macros embed CEF_LIB_* into set_target_properties strings. Windows
# backslashes are then parsed as CMake escapes (\U, \Y, …) and fail configure.
# Force forward slashes before find_package(CEF).
file(TO_CMAKE_PATH "${CEF_ROOT}" CEF_ROOT)

# The minimal distribution ships Release binaries only — build CEF bits Release.
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

# Chudware (and the rest of the host) uses the dynamic CRT (/MD). CEF's stock
# cmake defaults the wrapper to /MT; it must match /MD or the final link fails with
# LNK2038 RuntimeLibrary mismatch.
if(MSVC)
  set(CEF_RUNTIME_LIBRARY_FLAG "/MD" CACHE STRING "CEF CRT flag — must match host (/MD)" FORCE)
  # CEF defaults its wrapper to /Zi, whose shared PDB ccache cannot cache, so every build
  # compiled all of it again. /Z7 keeps the same debug info in each object.
  set(CEF_DEBUG_INFO_FLAG "/Z7" CACHE STRING "CEF debug info flag; /Z7 keeps objects cacheable" FORCE)
endif()

list(APPEND CMAKE_MODULE_PATH "${CEF_ROOT}/cmake")
set(CEF_ROOT "${CEF_ROOT}" CACHE INTERNAL "" FORCE)
# On Windows + Ninja, CEF's cef_variables.cmake clears CMAKE_CXX_FLAGS, _DEBUG and
# _RELEASE (CEF issue #2120). This file is include()d, so that clear lands in the
# host's own scope: every CEF-enabled Windows build compiled chudware.exe with no
# /O2 (MSVC's default is /Od), no /EHsc and no NDEBUG. Let CEF's wrapper
# subdirectory keep its choice (its targets carry CEF_COMPILER_FLAGS), then restore
# the host's flags so the GUI builds exactly as it does without CEF.
foreach(_chudware_flag_var CMAKE_CXX_FLAGS CMAKE_CXX_FLAGS_DEBUG CMAKE_CXX_FLAGS_RELEASE)
  set(_chudware_saved_${_chudware_flag_var} "${${_chudware_flag_var}}")
endforeach()
find_package(CEF REQUIRED)                       # sets CEF_* vars + macros
add_subdirectory("${CEF_ROOT}/libcef_dll" libcef_dll_wrapper)
foreach(_chudware_flag_var CMAKE_CXX_FLAGS CMAKE_CXX_FLAGS_DEBUG CMAKE_CXX_FLAGS_RELEASE)
  set(${_chudware_flag_var} "${_chudware_saved_${_chudware_flag_var}}")
endforeach()
if(MSVC AND CMAKE_BUILD_TYPE STREQUAL "Release" AND
   NOT CMAKE_CXX_FLAGS_RELEASE MATCHES "/O[12x]")
  message(FATAL_ERROR "CEF integration left the host's Release C++ flags without "
                      "optimization ('${CMAKE_CXX_FLAGS_RELEASE}')")
endif()
if(MSVC AND TARGET libcef_dll_wrapper)
  # Belt-and-suspenders: force dynamic CRT even if CEF macros re-inject /MT.
  set_property(TARGET libcef_dll_wrapper PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
  # Strip any leftover /MT from COMPILE_OPTIONS that CEF injects per-file.
  get_target_property(_cef_opts libcef_dll_wrapper COMPILE_OPTIONS)
  if(_cef_opts)
    list(FILTER _cef_opts EXCLUDE REGEX "^/MT")
    set_target_properties(libcef_dll_wrapper PROPERTIES COMPILE_OPTIONS "${_cef_opts}")
  endif()
endif()
add_logical_target("libcef_lib" "${CEF_LIB_DEBUG}" "${CEF_LIB_RELEASE}")
set_cef_target_out_dir()                         # → CEF_TARGET_OUT_DIR

# chudware_cef_program(<target> <name> <description>)
# Windows: makes bin/<name>.exe, the bootstrap program that loads the DLL <target> (named
# <name>.dll), with Chudware's icons, version and manifest. No-op on Linux, where <target>
# is the program. <name> may not be a target: CMake would take the program for that target.
function(chudware_cef_program _target _name _description)
  if(NOT WIN32)
    return()
  endif()
  # The tool that writes the program carries the program's resources itself.
  add_executable(${_name}_program ../tools/cef_program.cpp app.rc chudware.exe.manifest)
  chudware_version_resource(${_name}_program ${_name}.exe "${_description}")
  target_link_libraries(${_name}_program PRIVATE imagehlp)
  set_target_properties(${_name}_program PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/cef_program")
  set(_exe "${CMAKE_BINARY_DIR}/bin/${_name}.exe")
  add_custom_command(OUTPUT "${_exe}"
    COMMAND ${_name}_program "${CEF_ROOT}/Release/bootstrap.exe" "${_exe}"
    DEPENDS ${_name}_program "${CEF_ROOT}/Release/bootstrap.exe"
    VERBATIM)
  add_custom_target(${_name}_exe DEPENDS "${_exe}")
  add_dependencies(${_target} ${_name}_exe)
endfunction()

# --- OSR backend sources compiled INTO Chudware (guarded by the compile define) ---
target_sources(Chudware PRIVATE
  src/ui/widgets/cef/cef_web_view.cpp
  src/ui/widgets/cef/cef_rpc_bridge.cpp        # AppState/RPC side — NO CEF headers, stays C++17
  src/ui/widgets/cef/cef_osr_shot.cpp          # headless OSR render-to-PNG (--cef-shot)
  src/ui/widgets/cef/cef_stealth.cpp           # shared UA/hints + JS hardening
  src/ui/widgets/cef/cef_headless.cpp          # headless fetch/download (--cef-fetch/--cef-download)
  src/ui/widgets/cef/cef_daemon.cpp            # CEF host daemon over chudware_ipc (--cef-daemon)
  src/ui/widgets/cef/cef_spool_reaper.cpp       # GL/CEF-free startup cleanup for metrics PMAs
  src/ui/widgets/cef/cef_app.cpp)
if(WIN32)
  target_sources(Chudware PRIVATE src/ui/widgets/cef/cef_platform_windows.cpp
                                  src/ui/widgets/cef/cef_win_main.cpp)
  target_link_options(Chudware PRIVATE /ENTRY:ChudwareDllStartup)
  chudware_cef_program(Chudware chudware "Chudware")
else()
  target_sources(Chudware PRIVATE src/ui/widgets/cef/cef_platform_linux.cpp)
endif()

target_compile_definitions(Chudware PRIVATE CHUDWARE_ENABLE_CEF=1)
target_include_directories(Chudware PRIVATE "${CEF_ROOT}")
target_link_libraries(Chudware PRIVATE libcef_lib libcef_dll_wrapper ${CEF_STANDARD_LIBS})

# Load the STAGED libcef.so (next to the binary), not the SDK's build-time copy.
# CEF's Chrome runtime resolves icudtl.dat / *.pak relative to libcef.so's dir,
# and we stage those next to the binary — so libcef.so must load from $ORIGIN.
set_property(TARGET Chudware APPEND PROPERTY BUILD_RPATH "$ORIGIN")
set_property(TARGET Chudware APPEND PROPERTY INSTALL_RPATH "$ORIGIN")

# CEF headers use C++20 concepts (std::same_as, …). The host is C++17; only
# the cef/*.cpp TUs include CEF headers, so bump JUST those to C++20 (ABI-
# compatible with the C++17 objects at link time). cef_web_view.h itself is
# CEF-free, so nothing else needs bumping.
if(MSVC)
  set(_CEF_CXX20 "/std:c++20")
else()
  set(_CEF_CXX20 "-std=c++20")
endif()
# The structures these files share with CEF's wrapper depend on the API version the SDK
# compiled the wrapper for.
set(_CEF_API_DEFINES ${CEF_COMPILER_DEFINES})
list(FILTER _CEF_API_DEFINES INCLUDE REGEX "^CEF_")
set_source_files_properties(
  src/ui/widgets/cef/cef_web_view.cpp
  src/ui/widgets/cef/cef_osr_shot.cpp
  src/ui/widgets/cef/cef_stealth.cpp
  src/ui/widgets/cef/cef_headless.cpp
  src/ui/widgets/cef/cef_daemon.cpp
  src/ui/widgets/cef/cef_app.cpp
  src/ui/widgets/cef/cef_platform_linux.cpp
  src/ui/widgets/cef/cef_platform_windows.cpp
  src/ui/widgets/cef/cef_win_main.cpp
  PROPERTIES COMPILE_OPTIONS "${_CEF_CXX20}" COMPILE_DEFINITIONS "${_CEF_API_DEFINES}")

# --- mandatory subprocess helper -------------------------------------------------
# CEF's render/GPU/utility processes run this; CefExecuteProcess() dispatches them. Must
# sit next to Chudware at runtime. An executable on Linux; on Windows a DLL, which
# chudware.exe loads instead of chudware.dll in a sandboxed child process.
set(_CEF_PROCESS_SOURCES
  src/ui/widgets/cef/cef_app.cpp
  src/ui/widgets/cef/cef_spool_reaper.cpp
  src/ui/widgets/cef/cef_stealth.cpp   # render-process OnContextCreated injects this
  ../core/util/platform_paths.cpp)     # executable_dir() in the platform seam
if(WIN32)
  list(APPEND _CEF_PROCESS_SOURCES
    src/ui/widgets/cef/cef_platform_windows.cpp src/ui/widgets/cef/cef_win_main.cpp)
else()
  list(APPEND _CEF_PROCESS_SOURCES src/ui/widgets/cef/cef_platform_linux.cpp)
endif()

# cef_app.cpp asks this whether the network is locked down. A library of its own, because CEF
# compiles the sources of its programs without exceptions.
add_library(chudware_cef_egress STATIC ../core/agent/egress.cpp ../core/agent/paths.cpp)
target_include_directories(chudware_cef_egress PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../core)
target_link_libraries(chudware_cef_egress PRIVATE nlohmann_json::nlohmann_json)

# A small program that is all CEF: the helper and the sandbox test.
function(chudware_cef_target _target)
  if(WIN32)
    add_library(${_target} SHARED ${ARGN} ${_CEF_PROCESS_SOURCES})
    set_library_target_properties(${_target})
    target_link_options(${_target} PRIVATE /ENTRY:ChudwareDllStartup)
  else()
    add_executable(${_target} ${ARGN} ${_CEF_PROCESS_SOURCES})
    set_executable_target_properties(${_target})
  endif()
  if(UNIX AND NOT APPLE)
    # CEF's linker flags give the program an old-style DT_RPATH of "." (the CURRENT
    # directory, searched before LD_LIBRARY_PATH), and CMake adds the build machine's SDK
    # Release dir. So the helper loaded libcef.so from wherever it was started, and found
    # the staged copy only by accident. Load it from its own folder, as Chudware does.
    get_target_property(_flags ${_target} LINK_FLAGS)
    string(REPLACE "-Wl,-rpath,." "" _flags "${_flags}")
    set_target_properties(${_target} PROPERTIES
      LINK_FLAGS "${_flags}"
      BUILD_WITH_INSTALL_RPATH ON
      INSTALL_RPATH "$ORIGIN")
  endif()
  target_compile_definitions(${_target} PRIVATE CHUDWARE_ENABLE_CEF=1)
  target_include_directories(${_target} PRIVATE
    "${CEF_ROOT}" ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/../core)
  target_link_libraries(${_target}
    libcef_lib libcef_dll_wrapper ${CEF_STANDARD_LIBS} chudware_cef_egress)
  # These also include CEF headers (C++20 concepts).
  target_compile_options(${_target} PRIVATE "${_CEF_CXX20}")
  set_target_properties(${_target} PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
endfunction()

chudware_cef_target(chudware_cef_helper src/ui/widgets/cef/cef_helper_main.cpp)
if(WIN32)
  chudware_version_resource(chudware_cef_helper chudware_cef_helper.dll "Chudware web view")
endif()

# --- stage the CEF runtime next to the helper and Chudware -----------------------
set(CEF_TARGET_OUT_DIR "${CMAKE_BINARY_DIR}/bin")
copy_files(chudware_cef_helper "${CEF_BINARY_FILES}"   "${CEF_BINARY_DIR}"   "${CEF_TARGET_OUT_DIR}")
copy_files(chudware_cef_helper "${CEF_RESOURCE_FILES}" "${CEF_RESOURCE_DIR}" "${CEF_TARGET_OUT_DIR}")
if(WIN32)
  # Left in a build tree by the CEF versions before this layout; a package must not ship them.
  add_custom_command(TARGET chudware_cef_helper POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E rm -f
            "${CEF_TARGET_OUT_DIR}/chudware_cef_helper.exe" "${CEF_TARGET_OUT_DIR}/libEGL.dll"
            "${CEF_TARGET_OUT_DIR}/libGLESv2.dll" "${CEF_TARGET_OUT_DIR}/dxil.dll")
else()
  add_custom_command(TARGET chudware_cef_helper POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E rm -f
            "${CEF_TARGET_OUT_DIR}/libEGL.so" "${CEF_TARGET_OUT_DIR}/libGLESv2.so")
endif()
add_dependencies(Chudware chudware_cef_helper)

message(STATUS "Chudware: CEF backend enabled (CEF_ROOT=${CEF_ROOT}).")
