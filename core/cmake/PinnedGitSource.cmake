# Validate managed source before any upstream CMake runs. Local developer trees
# must be selected explicitly, never inferred from an existing cache directory.
include_guard(GLOBAL)
include(FetchContent)
find_package(Git REQUIRED)

function(chudware_require_pinned_git directory commit)
  execute_process(COMMAND "${GIT_EXECUTABLE}" --no-replace-objects -C "${directory}" rev-parse HEAD
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _head OUTPUT_STRIP_TRAILING_WHITESPACE)
  if(NOT _rc EQUAL 0 OR NOT _head STREQUAL commit)
    message(FATAL_ERROR "Unverified Git source identity: ${directory}; expected ${commit}")
  endif()
  execute_process(COMMAND "${GIT_EXECUTABLE}" --no-replace-objects -C "${directory}"
    for-each-ref "--format=%(refname)" refs/replace/
    RESULT_VARIABLE _replace_rc OUTPUT_VARIABLE _replacements OUTPUT_STRIP_TRAILING_WHITESPACE)
  if(NOT _replace_rc EQUAL 0 OR _replacements)
    message(FATAL_ERROR "Managed Git replacement refs are forbidden: ${directory}")
  endif()
  execute_process(COMMAND "${GIT_EXECUTABLE}" --no-replace-objects -C "${directory}" fsck --full --no-reflogs
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _fsck_out ERROR_VARIABLE _fsck_err
    OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_STRIP_TRAILING_WHITESPACE)
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "Git fsck failed for ${directory} (exit ${_rc}); delete it to fetch it again\n${_fsck_err}\n${_fsck_out}")
  endif()
endfunction()

# Whether Git can read the clone's HEAD and every object. Says nothing about which commit it is.
function(chudware_pinned_git_readable directory result)
  execute_process(COMMAND "${GIT_EXECUTABLE}" --no-replace-objects -C "${directory}" rev-parse HEAD
    RESULT_VARIABLE _rc OUTPUT_QUIET ERROR_QUIET)
  if(_rc EQUAL 0)
    execute_process(COMMAND "${GIT_EXECUTABLE}" --no-replace-objects -C "${directory}" fsck --full --no-reflogs
      RESULT_VARIABLE _rc OUTPUT_QUIET)
  endif()
  if(_rc EQUAL 0)
    set(${result} TRUE PARENT_SCOPE)
  else()
    set(${result} FALSE PARENT_SCOPE)
  endif()
endfunction()

# Clone one commit into `directory`, which must be absent or empty. The clone is made beside it
# and moved into place once Git can read all of it, so an interrupted configure leaves nothing
# that looks finished. A failed or damaged clone is thrown away and fetched again, three times
# in all. The caller still verifies the commit.
function(chudware_clone_pinned_git directory repository commit)
  file(GLOB _existing "${directory}/*")
  if(_existing)
    message(FATAL_ERROR "Unmanaged cached source rejected: ${directory}")
  endif()
  set(_partial "${directory}.partial")
  foreach(_attempt RANGE 1 3)
    file(REMOVE_RECURSE "${_partial}")
    execute_process(COMMAND "${GIT_EXECUTABLE}" init -q "${_partial}" RESULT_VARIABLE _rc)
    if(_rc EQUAL 0)
      # Without maintenance.auto=false the fetch starts `git maintenance` in the background,
      # which repacks the clone while fsck reads it: fsck then fails on packs that come and go.
      execute_process(COMMAND "${GIT_EXECUTABLE}" --no-replace-objects -C "${_partial}"
        -c http.sslVerify=true -c credential.helper= -c core.hooksPath= -c maintenance.auto=false -c gc.auto=0
        fetch --depth 1 "${repository}" "${commit}" RESULT_VARIABLE _rc)
    endif()
    if(_rc EQUAL 0)
      # A full commit in the cache path can push upstream files (e.g. doctest
      # examples) past MAX_PATH. Limit the Git for Windows setting to checkout.
      execute_process(COMMAND "${GIT_EXECUTABLE}" --no-replace-objects -C "${_partial}"
        -c core.hooksPath= -c core.longpaths=true checkout -q --detach "${commit}" RESULT_VARIABLE _rc)
    endif()
    if(_rc EQUAL 0)
      chudware_pinned_git_readable("${_partial}" _readable)
      if(_readable)
        file(REMOVE_RECURSE "${directory}")
        file(RENAME "${_partial}" "${directory}")
        return()
      endif()
    endif()
    message(STATUS "Fetch ${_attempt} of 3 of ${repository} ${commit} failed")
    if(_attempt LESS 3)
      execute_process(COMMAND "${CMAKE_COMMAND}" -E sleep 3)
    endif()
  endforeach()
  file(REMOVE_RECURSE "${_partial}")
  message(FATAL_ERROR "Pinned Git fetch failed three times: ${repository} ${commit}; nothing was cached")
endfunction()

function(chudware_materialize_pinned_git directory commit destination)
  chudware_require_pinned_git("${directory}" "${commit}")
  set(_archive "${destination}.tar")
  get_filename_component(_parent "${destination}" DIRECTORY)
  file(MAKE_DIRECTORY "${_parent}")
  execute_process(COMMAND "${GIT_EXECUTABLE}" --no-replace-objects -C "${directory}" archive
    --format=tar "--output=${_archive}" "${commit}"
    RESULT_VARIABLE _rc)
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "Pinned Git object export failed: ${directory}")
  endif()
  # Export authenticated objects into a fresh staging tree. Compare every source
  # file, then retain equal managed bytes/mtimes to avoid rebuilding the project.
  set(_staging "${destination}.staging")
  file(REMOVE_RECURSE "${_staging}")
  file(MAKE_DIRECTORY "${_staging}")
  file(ARCHIVE_EXTRACT INPUT "${_archive}" DESTINATION "${_staging}")
  file(REMOVE "${_archive}")
  file(GLOB_RECURSE _files LIST_DIRECTORIES FALSE RELATIVE "${_staging}" "${_staging}/*")
  foreach(_file IN LISTS _files)
    if(NOT EXISTS "${directory}/${_file}")
      message(FATAL_ERROR "Modified managed Git source rejected before CMake: ${directory}/${_file}")
    endif()
    file(SHA256 "${_staging}/${_file}" _expected)
    file(SHA256 "${directory}/${_file}" _actual)
    if(NOT _actual STREQUAL _expected)
      message(FATAL_ERROR "Modified managed Git source rejected before CMake: ${directory}/${_file}")
    endif()
  endforeach()
  if(IS_SYMLINK "${destination}")
    file(REMOVE "${destination}")
  endif()
  file(GLOB_RECURSE _old LIST_DIRECTORIES TRUE RELATIVE "${destination}" "${destination}/*")
  foreach(_file IN LISTS _old)
    # The freshly exported tree is the index. Scanning _files once per existing
    # path makes a warm configure quadratic in the number of dependency files.
    if(IS_SYMLINK "${destination}/${_file}" OR
       (NOT IS_DIRECTORY "${destination}/${_file}" AND
        (NOT EXISTS "${_staging}/${_file}" OR IS_DIRECTORY "${_staging}/${_file}")))
      file(REMOVE "${destination}/${_file}")
    endif()
  endforeach()
  foreach(_file IN LISTS _files)
    get_filename_component(_parent "${destination}/${_file}" DIRECTORY)
    file(MAKE_DIRECTORY "${_parent}")
    # COPY_FILE compares bytes itself. Only the 3.20 fallback needs to
    # pre-check unchanged files to avoid a subprocess per header.
    if(CMAKE_VERSION VERSION_LESS 3.21)
      if(EXISTS "${destination}/${_file}" AND NOT IS_DIRECTORY "${destination}/${_file}")
        file(SHA256 "${_staging}/${_file}" _expected)
        file(SHA256 "${destination}/${_file}" _existing)
        if(_existing STREQUAL _expected)
          continue()
        endif()
      endif()
      execute_process(COMMAND "${CMAKE_COMMAND}" -E copy_if_different
        "${_staging}/${_file}" "${destination}/${_file}" RESULT_VARIABLE _copy_rc)
    else()
      file(COPY_FILE "${_staging}/${_file}" "${destination}/${_file}"
        ONLY_IF_DIFFERENT RESULT _copy_rc)
    endif()
    if(NOT _copy_rc STREQUAL "0")
      message(FATAL_ERROR "Authenticated source publication failed: ${destination}/${_file}")
    endif()
  endforeach()
  file(REMOVE_RECURSE "${_staging}")
endfunction()

function(chudware_populate_pinned_git name repository commit)
  string(TOUPPER "${name}" _upper)
  if(FETCHCONTENT_SOURCE_DIR_${_upper})
    if(NOT CHUDWARE_DEVELOPER_BUILD OR DEFINED ENV{CI} OR DEFINED ENV{CHUDWARE_RELEASE_CHANNEL})
      message(FATAL_ERROR "Local ${name} source override is development-only")
    endif()
    message(WARNING "${name}: LOCAL SOURCE ${FETCHCONTENT_SOURCE_DIR_${_upper}}; not authenticated release source")
    set(${name}_SOURCE_DIR "${FETCHCONTENT_SOURCE_DIR_${_upper}}" PARENT_SCOPE)
    set(${name}_BINARY_DIR "${CMAKE_BINARY_DIR}/_deps/${name}-build" PARENT_SCOPE)
    return()
  endif()
  # Shallow fetch by full commit, not a mutable tag. No dependency-provider or
  # generated population script may execute cached source before validation.
  set(_cached "${FETCHCONTENT_BASE_DIR}/${name}-git-${commit}")
  # Reuse only already verified legacy Git caches. Archive-only caches from
  # older builds stay untouched; acquire their pinned source in a new directory.
  set(_legacy "${FETCHCONTENT_BASE_DIR}/${name}-src")
  if(NOT EXISTS "${_cached}" AND EXISTS "${_legacy}/.git")
    execute_process(COMMAND "${GIT_EXECUTABLE}" --no-replace-objects -C "${_legacy}" rev-parse HEAD
      RESULT_VARIABLE _legacy_rc OUTPUT_VARIABLE _legacy_head OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(_legacy_rc EQUAL 0 AND _legacy_head STREQUAL commit)
      set(_cached "${_legacy}")
    endif()
  endif()
  # A damaged clone in this module's own cache directory is fetched again. One that
  # Git can read but that is not the pinned source is rejected below, not replaced.
  if(EXISTS "${_cached}")
    chudware_pinned_git_readable("${_cached}" _readable)
    if(NOT _readable)
      message(STATUS "Discarding the damaged clone ${_cached}")
      file(REMOVE_RECURSE "${_cached}")
    endif()
  endif()
  if(NOT EXISTS "${_cached}")
    chudware_clone_pinned_git("${_cached}" "${repository}" "${commit}")
  endif()
  # chudware_materialize_pinned_git verifies both cached and new checkouts
  # before export, including a full fsck.
  set(${name}_BINARY_DIR "${FETCHCONTENT_BASE_DIR}/${name}-build" PARENT_SCOPE)
  set(_source "${CMAKE_BINARY_DIR}/authenticated-source/${name}")
  chudware_materialize_pinned_git("${_cached}" "${commit}" "${_source}")
  set(${name}_SOURCE_DIR "${_source}" PARENT_SCOPE)
endfunction()
