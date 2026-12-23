# UTF-8 as the process code page on Windows.
#
# Strings in this codebase are UTF-8, but on Windows fopen, std::ifstream(std::string),
# std::filesystem::path(std::string), path.string(), getenv and every Win32 "A" call use
# the process code page: 1252 on a Western system, which garbles "Jürgen" and cannot hold
# "山田". The manifest makes that code page UTF-8 (Windows 10 1903 and later; older
# versions ignore it). Only the .exe decides, so libchudware.dll follows whichever
# process loads it. Tests and tools get the manifest too, so they run as the app does.
#
# chudware_apply_utf8_manifest([<target>...]) adds it to every executable the calling
# directory has defined so far, and to the named ones from other directories; call it
# after the last add_executable().
#
# chudware_add_utf8_manifest_test(<name> <target>...) registers a test that reads the
# linked programs and fails when one of them lost the manifest. Targets this
# configuration does not build are left out.
set(_CHUDWARE_UTF8_MANIFEST_DIR "${CMAKE_CURRENT_LIST_DIR}")

function(chudware_apply_utf8_manifest)
  if(NOT MSVC)
    return()
  endif()
  get_property(_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
  foreach(_target IN LISTS _targets ARGN)
    get_target_property(_type "${_target}" TYPE)
    if(_type STREQUAL "EXECUTABLE")
      target_sources("${_target}" PRIVATE "${_CHUDWARE_UTF8_MANIFEST_DIR}/chudware.utf8.manifest")
    endif()
  endforeach()
endfunction()

function(chudware_add_utf8_manifest_test _name)
  if(NOT MSVC)
    return()
  endif()
  set(_files "")
  foreach(_target IN LISTS ARGN)
    if(TARGET "${_target}")
      get_target_property(_type "${_target}" TYPE)
      if(_type STREQUAL "SHARED_LIBRARY")
        # chudware.dll, whose program is the .exe of the same name (host/cmake/cef.cmake).
        list(APPEND _files
          "$<TARGET_FILE_DIR:${_target}>/$<TARGET_FILE_BASE_NAME:${_target}>.exe")
      else()
        list(APPEND _files "$<TARGET_FILE:${_target}>")
      endif()
    endif()
  endforeach()
  if(_files)
    add_test(NAME "${_name}" COMMAND "${CMAKE_COMMAND}"
      -P "${_CHUDWARE_UTF8_MANIFEST_DIR}/CheckUtf8Manifest.cmake" ${_files})
  endif()
endfunction()
