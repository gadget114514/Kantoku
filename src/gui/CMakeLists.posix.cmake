# Minimal native WebView host shell for macOS (WKWebView) and Linux
# (WebKitGTK).  The Windows WebView2 host lives in CMakeLists.txt.
#
# The shell is built as a static library: it provides IWebViewHost for the
# platform WebView so the GUI frontend can be linked on top, without pulling a
# desktop toolkit into the headless `kantoku-cli` build.

add_library(kantoku_gui_host STATIC)
target_include_directories(kantoku_gui_host PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(kantoku_gui_host PUBLIC kantoku_core)
target_compile_features(kantoku_gui_host PUBLIC cxx_std_20)

if(APPLE)
  target_sources(kantoku_gui_host PRIVATE webview_host_macos.mm)
  target_link_libraries(kantoku_gui_host PUBLIC
    "-framework Cocoa"
    "-framework WebKit")
else()
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(GTK3 REQUIRED IMPORTED_TARGET gtk+-3.0)
  pkg_check_modules(WEBKIT2GTK REQUIRED IMPORTED_TARGET webkit2gtk-4.1)
  target_sources(kantoku_gui_host PRIVATE webview_host_linux.cpp)
  target_link_libraries(kantoku_gui_host PUBLIC
    PkgConfig::GTK3
    PkgConfig::WEBKIT2GTK)
endif()
