# host/cmake/webview2.cmake — the Microsoft Edge WebView2 browser backend.
#
# Included only when CHUDWARE_ENABLE_WEBVIEW2=ON (see host/CMakeLists.txt). Only headers and
# the static loader come from the SDK: nothing is staged beside chudware.exe. The browser is
# the WebView2 Runtime that Windows installs and Microsoft updates (docs/design/webview2.md).

include("${CMAKE_CURRENT_SOURCE_DIR}/../core/cmake/AuthenticatedArchive.cmake")

# SHA-256 of the nuget.org package, recorded after checking its SHA-512 against the nuget.org
# catalog and its Microsoft author signature (`dotnet nuget verify`).
set(_webview2_version 1.0.4314.35)
set(_webview2_sdk "${CMAKE_BINARY_DIR}/_deps/webview2-src")  # collect_licenses.py reads _deps/*
chudware_authenticated_archive(
  "https://api.nuget.org/v3-flatcontainer/microsoft.web.webview2/${_webview2_version}/microsoft.web.webview2.${_webview2_version}.nupkg"
  "${CMAKE_BINARY_DIR}/_downloads/microsoft.web.webview2.${_webview2_version}.nupkg"
  90778deb1b77e36292828b4b5833c9255c27533f40e0ddd55891ae718944edc4
  "${_webview2_sdk}")

add_library(chudware_webview2 INTERFACE)
target_include_directories(chudware_webview2 SYSTEM INTERFACE "${_webview2_sdk}/build/native/include")
target_link_libraries(chudware_webview2 INTERFACE
  "${_webview2_sdk}/build/native/x64/WebView2LoaderStatic.lib" version ole32 shell32 advapi32)

target_sources(Chudware PRIVATE
  src/ui/widgets/webview2/webview2_browser.cpp
  src/ui/widgets/webview2/webview2_web_view.cpp
  src/ui/widgets/cef/cef_rpc_bridge.cpp)  # vendor URL and session RPCs; has no CEF dependency
target_compile_definitions(Chudware PRIVATE CHUDWARE_ENABLE_WEBVIEW2=1)
target_link_libraries(Chudware PRIVATE chudware_webview2)

message(STATUS "Chudware: WebView2 backend enabled (SDK ${_webview2_version}).")
