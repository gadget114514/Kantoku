# Native WebView2 host (kantoku.exe).  Windows only: the shared web assets
# under web/ are embedded into the binary and served from a private virtual
# host, so the GUI never needs a local HTTP server or network access.

# macOS (WKWebView) and Linux (WebKitGTK) only need the platform host shell;
# the full Windows host below does not apply there.
if(NOT WIN32)
  include("${CMAKE_CURRENT_LIST_DIR}/CMakeLists.posix.cmake")
  return()
endif()

set(KANTOKU_WEBVIEW2_VERSION "1.0.3351.48" CACHE STRING
    "Microsoft.Web.WebView2 NuGet package version")
set(KANTOKU_WEBVIEW2_ARCH "x64")

set(KANTOKU_WEBVIEW2_ROOT "${CMAKE_BINARY_DIR}/_deps/webview2")
set(KANTOKU_WEBVIEW2_INCLUDE_DIR "${KANTOKU_WEBVIEW2_ROOT}/include")
set(KANTOKU_WEBVIEW2_LIB
    "${KANTOKU_WEBVIEW2_ROOT}/${KANTOKU_WEBVIEW2_ARCH}/WebView2LoaderStatic.lib")

if(NOT EXISTS "${KANTOKU_WEBVIEW2_INCLUDE_DIR}/WebView2.h"
   OR NOT EXISTS "${KANTOKU_WEBVIEW2_LIB}")
  set(_nupkg
      "${KANTOKU_WEBVIEW2_ROOT}/microsoft.web.webview2.${KANTOKU_WEBVIEW2_VERSION}.nupkg")
  message(STATUS "Fetching Microsoft.Web.WebView2 ${KANTOKU_WEBVIEW2_VERSION}")
  file(DOWNLOAD
    "https://api.nuget.org/v3-flatcontainer/microsoft.web.webview2/${KANTOKU_WEBVIEW2_VERSION}/microsoft.web.webview2.${KANTOKU_WEBVIEW2_VERSION}.nupkg"
    "${_nupkg}"
    STATUS _webview2_download_status
    TLS_VERIFY ON)
  list(GET _webview2_download_status 0 _webview2_download_code)
  if(NOT _webview2_download_code EQUAL 0)
    message(FATAL_ERROR
      "Failed to download the WebView2 SDK: ${_webview2_download_status}")
  endif()
  file(ARCHIVE_EXTRACT
    INPUT "${_nupkg}"
    DESTINATION "${KANTOKU_WEBVIEW2_ROOT}/package")
  file(COPY "${KANTOKU_WEBVIEW2_ROOT}/package/build/native/include"
       DESTINATION "${KANTOKU_WEBVIEW2_ROOT}")
  file(COPY
       "${KANTOKU_WEBVIEW2_ROOT}/package/build/native/${KANTOKU_WEBVIEW2_ARCH}/WebView2LoaderStatic.lib"
       DESTINATION "${KANTOKU_WEBVIEW2_ROOT}/${KANTOKU_WEBVIEW2_ARCH}")
  if(NOT EXISTS "${KANTOKU_WEBVIEW2_INCLUDE_DIR}/WebView2.h"
     OR NOT EXISTS "${KANTOKU_WEBVIEW2_LIB}")
    message(FATAL_ERROR "The WebView2 SDK package did not contain the expected files")
  endif()
endif()

# --- Embedded frontend assets ---------------------------------------------
set(KANTOKU_WEB_DIR "${CMAKE_SOURCE_DIR}/web")
file(GLOB_RECURSE KANTOKU_WEB_ASSET_FILES CONFIGURE_DEPENDS
     "${KANTOKU_WEB_DIR}/*")
set(KANTOKU_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(KANTOKU_WEB_ASSETS_CPP "${KANTOKU_GENERATED_DIR}/web_assets.cpp")

add_custom_command(
  OUTPUT "${KANTOKU_WEB_ASSETS_CPP}"
  COMMAND ${CMAKE_COMMAND}
          -DWEB_DIR=${KANTOKU_WEB_DIR}
          -DOUTPUT=${KANTOKU_WEB_ASSETS_CPP}
          -P "${CMAKE_CURRENT_SOURCE_DIR}/embed_web_assets.cmake"
  DEPENDS ${KANTOKU_WEB_ASSET_FILES}
          "${CMAKE_CURRENT_SOURCE_DIR}/embed_web_assets.cmake"
  COMMENT "Embedding web assets into kantoku.exe"
  VERBATIM)

add_executable(kantoku WIN32
  main_windows.cpp
  webview_host.cpp
  native_bridge.cpp
  kantoku.rc
  "${KANTOKU_WEB_ASSETS_CPP}"
)

target_include_directories(kantoku PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${KANTOKU_WEBVIEW2_INCLUDE_DIR}")
target_link_libraries(kantoku PRIVATE
  kantoku_core
  "${KANTOKU_WEBVIEW2_LIB}"
  comctl32
  ole32
  shell32
  shlwapi
  user32
  gdi32
  advapi32
  version)
target_compile_definitions(kantoku PRIVATE
  UNICODE
  _UNICODE
  WIN32_LEAN_AND_MEAN
  NOMINMAX)
target_compile_features(kantoku PRIVATE cxx_std_20)

# Catalog loaders are external programs. Staging them next to kantoku.exe lets
# the seeded loader definitions (which use the {app_dir} placeholder) work in
# both development builds and installed copies.
if(TARGET free-llm-list AND TARGET awesome-free-ai-apis AND TARGET predefined-ai-apis)
  add_dependencies(kantoku free-llm-list awesome-free-ai-apis predefined-ai-apis)
  add_custom_command(TARGET kantoku POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:free-llm-list>" "$<TARGET_FILE_DIR:kantoku>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:awesome-free-ai-apis>" "$<TARGET_FILE_DIR:kantoku>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:predefined-ai-apis>" "$<TARGET_FILE_DIR:kantoku>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_SOURCE_DIR}/config/builtin-providers.json"
            "$<TARGET_FILE_DIR:kantoku>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_SOURCE_DIR}/config/local-llm-apis.json"
            "$<TARGET_FILE_DIR:kantoku>"
    COMMENT "Staging catalog loader executables and builtin-providers.json next to kantoku.exe")
endif()

# The PTY tab is backed by the optional kantoku_pty module.  When the module is
# not built the pty.* RPC methods stay registered but answer Unsupported.
if(TARGET kantoku_pty)
  target_sources(kantoku PRIVATE pty_host.cpp)
  target_link_libraries(kantoku PRIVATE kantoku_pty)
endif()

if(TARGET kantoku_plugin_comfyui)
  add_dependencies(kantoku kantoku_plugin_comfyui)
  add_custom_command(TARGET kantoku POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            "$<TARGET_FILE_DIR:kantoku_plugin_comfyui>"
            "$<TARGET_FILE_DIR:kantoku>/plugins/comfyui")
endif()

set_target_properties(kantoku PROPERTIES
  VS_DEBUGGER_WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
