# MSVC LTCG redoes code generation for every /GL object a program links, so each
# test executable relinks a slice of the engine. One engine-sized link peaks
# near 13 GiB and several together can exhaust memory, while a test link
# peaks between 0.2 and 6 GiB. Engine-sized links (chudware_msvc_lto_large_link) run
# one at a time; the other links share a pool sized from physical memory, so
# they no longer wait behind each other. Compilation stays parallel. An
# explicitly selected caller link pool is honored.
if(MSVC AND CMAKE_GENERATOR MATCHES "^Ninja" AND NOT DEFINED CMAKE_JOB_POOL_LINK)
  cmake_host_system_information(RESULT _chudware_memory QUERY TOTAL_PHYSICAL_MEMORY)
  cmake_host_system_information(RESULT _chudware_cores QUERY NUMBER_OF_LOGICAL_CORES)
  # Keep 16 GiB for an engine link and its neighbours, then 6 GiB, the largest
  # test link, per other link. Each LTCG link runs several code generation
  # threads of its own.
  math(EXPR _chudware_links "(${_chudware_memory} - 16384) / 6144")
  math(EXPR _chudware_link_cores "${_chudware_cores} / 2")
  if(_chudware_links GREATER _chudware_link_cores)
    set(_chudware_links ${_chudware_link_cores})
  endif()
  get_property(_chudware_link_pools GLOBAL PROPERTY JOB_POOLS)
  if(NOT _chudware_link_pools)
    set(_chudware_link_pools ${CMAKE_JOB_POOLS})
  endif()
  list(APPEND _chudware_link_pools chudware_msvc_lto_link=1)
  if(_chudware_links GREATER 1)
    list(APPEND _chudware_link_pools chudware_msvc_lto_small_link=${_chudware_links})
    set(CMAKE_JOB_POOL_LINK chudware_msvc_lto_small_link)
    message(STATUS "MSVC LTCG: engine-sized links one at a time, up to ${_chudware_links} others beside them")
  else()
    # Too little memory to run anything beside an engine link: one link at a time.
    set(CMAKE_JOB_POOL_LINK chudware_msvc_lto_link)
  endif()
  list(REMOVE_DUPLICATES _chudware_link_pools)
  set_property(GLOBAL PROPERTY JOB_POOLS "${_chudware_link_pools}")
endif()

# LTCG code generation runs on 4 threads by default, so the engine link, which no
# pool can split, leaves most of a release runner's cores idle. 8 is the most the
# linker takes; it changes only the thread count, not the generated code.
if(MSVC)
  add_link_options(/CGTHREADS:8)
endif()

# Run an engine-sized link one at a time when the pools above are in use.
function(chudware_msvc_lto_large_link)
  get_property(_pools GLOBAL PROPERTY JOB_POOLS)
  if("chudware_msvc_lto_link=1" IN_LIST _pools)
    set_property(TARGET ${ARGN} PROPERTY JOB_POOL_LINK chudware_msvc_lto_link)
  endif()
endfunction()
