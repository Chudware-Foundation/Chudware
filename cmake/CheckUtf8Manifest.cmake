# cmake -P CheckUtf8Manifest.cmake <program>...
# Fails unless each program embeds the manifest that makes UTF-8 its process code page.
set(_failed "")
math(EXPR _last "${CMAKE_ARGC} - 1")
foreach(_i RANGE 3 ${_last})
  set(_program "${CMAKE_ARGV${_i}}")
  file(STRINGS "${_program}" _found LIMIT_COUNT 1
    REGEX "<activeCodePage[^>]*>UTF-8</activeCodePage>")
  if(_found)
    message(STATUS "UTF-8 code page: ${_program}")
  else()
    list(APPEND _failed "${_program}")
  endif()
endforeach()
if(_failed)
  list(JOIN _failed "\n  " _failed)
  message(FATAL_ERROR "no UTF-8 activeCodePage manifest in:\n  ${_failed}")
endif()
