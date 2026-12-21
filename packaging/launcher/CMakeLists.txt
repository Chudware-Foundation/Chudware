# The release sidecar launcher (sidecar_launcher.c), built by packaging/stage_python_runtime.py
# against the bundled runtime it stages. Not part of the core or host builds.
cmake_minimum_required(VERSION 3.24)
project(chudware_sidecar_launcher C)

set(CHUDWARE_PYTHON_INCLUDE "" CACHE PATH "Python.h folder of the bundled runtime")
set(CHUDWARE_PYTHON_LIBRARY "" CACHE FILEPATH "libpython (Linux) or pythonXY.lib (Windows) to link")
set(CHUDWARE_PROTECTED_ASSETS_INCLUDE "" CACHE PATH "Folder holding chudware_protected_assets.h")
set(CHUDWARE_VERSION "0.0.0" CACHE STRING "Release version stamped into the Windows executable")
foreach(required CHUDWARE_PYTHON_INCLUDE CHUDWARE_PYTHON_LIBRARY CHUDWARE_PROTECTED_ASSETS_INCLUDE)
    if(NOT ${required})
        message(FATAL_ERROR "${required} is required")
    endif()
endforeach()

add_executable(chudware-sidecar sidecar_launcher.c)
target_include_directories(chudware-sidecar PRIVATE
    "${CHUDWARE_PYTHON_INCLUDE}" "${CHUDWARE_PROTECTED_ASSETS_INCLUDE}")
target_link_libraries(chudware-sidecar PRIVATE "${CHUDWARE_PYTHON_LIBRARY}")
if(WIN32)
    string(REGEX MATCH "^[0-9]+\\.[0-9]+\\.[0-9]+" numeric "${CHUDWARE_VERSION}")
    string(REPLACE "." "," CHUDWARE_VERSION_COMMAS "${numeric},0")
    configure_file(sidecar_launcher.rc.in "${CMAKE_CURRENT_BINARY_DIR}/sidecar_launcher.rc" @ONLY)
    target_sources(chudware-sidecar PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/sidecar_launcher.rc")
    target_compile_definitions(chudware-sidecar PRIVATE UNICODE _UNICODE)
    set_property(TARGET chudware-sidecar PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")
    # pyconfig.h names pythonXY.lib in a #pragma comment(lib), which the linker looks up on
    # its search path.
    get_filename_component(python_libs "${CHUDWARE_PYTHON_LIBRARY}" DIRECTORY)
    target_link_directories(chudware-sidecar PRIVATE "${python_libs}")
else()
    # libpython sits in the runtime's lib folder: <payload>/usr/lib/chudware-python/lib.
    set_target_properties(chudware-sidecar PROPERTIES
        BUILD_RPATH "\$ORIGIN/../lib/chudware-python/lib"
        INSTALL_RPATH "\$ORIGIN/../lib/chudware-python/lib")
endif()
