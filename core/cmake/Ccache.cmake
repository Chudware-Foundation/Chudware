# Reuse objects between checkouts with the same build layout. An explicit
# C++ launcher (even an empty one) opts out of automatic setup. Emscripten
# wraps clang via EM_COMPILER_WRAPPER instead.
if(EMSCRIPTEN OR DEFINED CMAKE_CXX_COMPILER_LAUNCHER)
  return()
endif()

function(_chudware_configure_ccache)
  get_filename_component(_root "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
  find_program(CHUDWARE_CCACHE ccache)
  if(CHUDWARE_CCACHE)
    # Older launchers interpret key=value options as the compiler name.
    execute_process(COMMAND "${CHUDWARE_CCACHE}" --version
      OUTPUT_VARIABLE _version ERROR_QUIET)
    string(REGEX MATCH "[0-9]+\\.[0-9]+" _ccache_version "${_version}")
  endif()

  foreach(_lang C CXX)
    if(NOT CMAKE_${_lang}_COMPILER OR DEFINED CMAKE_${_lang}_COMPILER_LAUNCHER)
      continue()
    endif()
    get_filename_component(_compiler "${CMAKE_${_lang}_COMPILER}" REALPATH)
    get_filename_component(_name "${_compiler}" NAME_WE)
    if(_name STREQUAL "ccache")
      # Fedora's compiler symlinks already invoke ccache.
      set(_launcher "")
    elseif(CHUDWARE_CCACHE)
      set(_launcher "${CHUDWARE_CCACHE}")
    else()
      continue()
    endif()
    if(NOT DEFINED ENV{CCACHE_BASEDIR})
      if(_launcher AND _ccache_version VERSION_GREATER_EQUAL 4.8)
        list(APPEND _launcher "base_dir=${_root}")
      else()
        list(PREPEND _launcher "${CMAKE_COMMAND}" -E env "CCACHE_BASEDIR=${_root}")
      endif()
    endif()
    if(CMAKE_${_lang}_COMPILER_ID STREQUAL "MSVC" AND NOT _name STREQUAL "ccache"
       AND _ccache_version VERSION_GREATER_EQUAL 4.8)
      # MSVC hashes the build directory even in Release. Keep it for debug
      # information, including the targets that explicitly request /Z7.
      if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.25 AND CMAKE_BUILD_TYPE STREQUAL "Release"
         AND NOT DEFINED CMAKE_MSVC_DEBUG_INFORMATION_FORMAT
         AND NOT "${CMAKE_${_lang}_FLAGS} ${CMAKE_${_lang}_FLAGS_RELEASE}" MATCHES "[-/]Z[7iI]"
         AND NOT DEFINED ENV{CCACHE_HASHDIR} AND NOT DEFINED ENV{CCACHE_NOHASHDIR})
        set(_debug "$<FILTER:$<TARGET_PROPERTY:COMPILE_OPTIONS>,INCLUDE,^[-/]Z[7iI]>")
        # A false conditional launcher argument becomes "" before cl.exe in
        # Ninja. Give ccache an explicit value for both kinds of target.
        list(APPEND _launcher
          "hash_dir=$<IF:$<OR:$<BOOL:${_debug}>,$<BOOL:$<TARGET_PROPERTY:MSVC_DEBUG_INFORMATION_FORMAT>>>,true,false>")
      endif()
      # Ninja already requests /showIncludes. Use it to avoid a second
      # preprocessing pass on misses.
      if(CMAKE_GENERATOR MATCHES "^Ninja" AND _ccache_version VERSION_GREATER_EQUAL 4.14
         AND NOT DEFINED ENV{CCACHE_DEPEND} AND NOT DEFINED ENV{CCACHE_NODEPEND})
        list(APPEND _launcher depend_mode=true)
      endif()
    endif()
    if(_launcher)
      set(CMAKE_${_lang}_COMPILER_LAUNCHER "${_launcher}" PARENT_SCOPE)
    endif()
    if(_lang STREQUAL "CXX")
      set(_chudware_uses_ccache ON PARENT_SCOPE)
      message(STATUS "Compiler cache: ccache (C++)")
    endif()
  endforeach()
endfunction()

_chudware_configure_ccache()
