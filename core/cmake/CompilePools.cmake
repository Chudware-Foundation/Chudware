# Keep a few large translation units from occupying all of memory at once.
# Earlier CMake versions can only pool whole targets, which would throttle
# the many small files alongside them.
function(chudware_limit_heavy_compiles)
  if(CMAKE_VERSION VERSION_LESS 4.2 OR NOT CMAKE_GENERATOR MATCHES "^Ninja"
     OR DEFINED CMAKE_JOB_POOL_COMPILE OR EMSCRIPTEN OR APPLE)
    return()
  endif()
  # session.cpp peaks around 3 GiB with GCC -O3. Budget half the available
  # RAM for large compiles, leaving the other half for ordinary jobs. This
  # is a configure-time scheduling hint, not a hard process memory limit.
  cmake_host_system_information(RESULT _available QUERY AVAILABLE_PHYSICAL_MEMORY)
  math(EXPR _jobs "${_available} / 6144")
  if(_jobs LESS 1)
    set(_jobs 1)
  endif()
  get_property(_pools GLOBAL PROPERTY JOB_POOLS)
  if(NOT _pools)
    set(_pools ${CMAKE_JOB_POOLS})
  endif()
  list(APPEND _pools chudware_heavy=${_jobs})
  set_property(GLOBAL PROPERTY JOB_POOLS "${_pools}")
  set_property(SOURCE ${ARGN} PROPERTY JOB_POOL_COMPILE chudware_heavy)
endfunction()
