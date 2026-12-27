cmake_minimum_required(VERSION 3.20)

project(Kantoku VERSION 0.0.7 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(KANTOKU_ENABLE_PTY "Build the optional kantoku_pty module" ON)

# The Windows installer packages release binaries. Linking the MSVC runtime
# statically keeps that payload self-contained (no VC++ Redistributable
# prerequisite). Kept OFF by default so normal development builds are unchanged.
option(KANTOKU_STATIC_MSVC_RUNTIME "Link the MSVC runtime statically on Windows" OFF)
if(MSVC AND KANTOKU_STATIC_MSVC_RUNTIME)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  message(STATUS "KANTOKU_STATIC_MSVC_RUNTIME=ON (MSVC runtime linked statically)")
endif()

if(WIN32)
  option(KANTOKU_ENABLE_GUI "Build the native WebView2 GUI (kantoku.exe)" ON)
else()
  option(KANTOKU_ENABLE_GUI
    "Build the native WebView GUI shell (WKWebView on macOS, WebKitGTK on Linux)"
    OFF)
endif()

if(APPLE AND KANTOKU_ENABLE_GUI)
  enable_language(OBJCXX)
endif()

if(MSVC)
  add_compile_options(/utf-8 /W3 /FS)
endif()

find_package(nlohmann_json 3.11 QUIET)
if(nlohmann_json_FOUND)
  set(KANTOKU_JSON_TARGET nlohmann_json::nlohmann_json)
else()
  set(KANTOKU_JSON_INCLUDE_DIR "${CMAKE_BINARY_DIR}/_deps/nlohmann_json")
  set(KANTOKU_JSON_HEADER "${KANTOKU_JSON_INCLUDE_DIR}/nlohmann/json.hpp")
  if(NOT EXISTS "${KANTOKU_JSON_HEADER}")
    file(MAKE_DIRECTORY "${KANTOKU_JSON_INCLUDE_DIR}/nlohmann")
    file(DOWNLOAD
      "https://raw.githubusercontent.com/nlohmann/json/v3.11.3/single_include/nlohmann/json.hpp"
      "${KANTOKU_JSON_HEADER}"
      STATUS KANTOKU_JSON_DOWNLOAD_STATUS
      TLS_VERIFY ON)
    list(GET KANTOKU_JSON_DOWNLOAD_STATUS 0 KANTOKU_JSON_DOWNLOAD_CODE)
    if(NOT KANTOKU_JSON_DOWNLOAD_CODE EQUAL 0)
      message(FATAL_ERROR "Failed to obtain nlohmann/json: ${KANTOKU_JSON_DOWNLOAD_STATUS}")
    endif()
  endif()
  add_library(kantoku_json INTERFACE)
  target_include_directories(kantoku_json SYSTEM INTERFACE "${KANTOKU_JSON_INCLUDE_DIR}")
  set(KANTOKU_JSON_TARGET kantoku_json)
endif()

if(WIN32)
  set(KANTOKU_PLATFORM_SOURCES
    src/platform/platform_windows.cpp
    src/platform/private_paths.cpp
    src/platform/process_windows.cpp
    src/platform/child_process_windows.cpp
    src/platform/named_pipe_windows.cpp
  )
else()
  set(KANTOKU_PLATFORM_SOURCES
    src/platform/platform_posix.cpp
    src/platform/private_paths.cpp
  )
endif()

add_library(kantoku_core STATIC
  ${KANTOKU_PLATFORM_SOURCES}
  src/core/exec/command_risk.cpp
  src/core/exec/json_transfer.cpp
  src/core/exec/json_utf8.cpp
  src/core/exec/log_store.cpp
  src/core/exec/projection.cpp
  src/core/exec/sandbox.cpp
  src/core/exec/stream_json.cpp
  src/core/exec/text.cpp
  src/core/fs/file_browser.cpp
  src/core/git/worktree.cpp
  src/core/recall/recall.cpp
  src/core/tools/recall_tool.cpp
  src/core/mcp/mcp_types.cpp
  src/core/mcp/mcp_config.cpp
  src/core/mcp/mcp_transport.cpp
  src/core/mcp/mcp_stdio_transport.cpp
  src/core/mcp/mcp_pipe_transport.cpp
  src/core/mcp/mcp_http_transport.cpp
  src/core/mcp/mcp_client.cpp
  src/core/mcp/mcp_manager.cpp
  src/core/mcp/mcp_tools.cpp
  src/core/mcp/mcp_server.cpp
  src/core/session/session.cpp
  src/core/session/session_store.cpp
  src/core/secrets/key_store.cpp
  src/core/secrets/provider_keys.cpp
  src/core/project/ports.cpp
  src/core/project/project.cpp
  src/core/project/graph.cpp
  src/core/project/plan.cpp
  src/core/llm/sse.cpp
  src/core/llm/provider.cpp
  src/core/llm/openai_provider.cpp
  src/core/llm/anthropic_provider.cpp
  src/core/llm/model_catalog.cpp
  src/core/llm/message_codec.cpp
  src/core/proxy/llm_proxy.cpp
  src/core/task/task.cpp
  src/core/task/task_verify.cpp
  src/core/task/task_markdown.cpp
  src/core/agent/agent_config.cpp
  src/core/agent/context_assembler.cpp
  src/core/agent/compactor.cpp
  src/core/agent/agent_loop.cpp
  src/core/harness/harness.cpp
  src/core/harness/builtin_harnesses.cpp
  src/core/harness/harness_registry.cpp
  src/core/harness/resolve.cpp
  src/core/topic/topic_shift.cpp
  src/core/router/task_kind.cpp
  src/core/router/router.cpp
  src/core/rpc/rpc_protocol.cpp
  src/core/rpc/rpc_agent.cpp
  src/core/rpc/rpc_dispatcher.cpp
  src/core/rpc/rpc_catalog.cpp
  src/core/rpc/rpc_server.cpp
  src/core/compaction/strategy.cpp
  src/core/compaction/pipeline.cpp
  src/core/eval/evaluator.cpp
  src/core/hancho/hancho.cpp
  src/core/hancho/hancho_client.cpp
  src/core/hancho/hancho_bridge.cpp
  src/core/supervisor/types.cpp
  src/core/supervisor/action_protocol.cpp
  src/core/supervisor/brief.cpp
  src/core/supervisor/policy.cpp
  src/core/supervisor/boundary_guard.cpp
  src/core/supervisor/concurrency.cpp
  src/core/supervisor/runtime.cpp
  src/core/supervisor/session_manager.cpp
  src/core/supervisor/supervisor_loop.cpp
  src/core/supervisor/supervisor_llm.cpp
  src/core/supervisor/work_backend.cpp
  src/core/supervisor/session_work_backend.cpp
  src/core/supervisor/hancho_work_backend.cpp
  src/core/supervisor/tool_set.cpp
  src/core/tools/tool.cpp
  src/core/tools/tool_registry.cpp
  src/core/tools/builtin_tools.cpp
  src/core/tools/progress_tool.cpp
  src/core/tools/session_tools.cpp
  src/core/plugins/plugin_host.cpp
  src/core/tools/supervisor_tools.cpp
)
target_include_directories(kantoku_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
# SQLite 3.53.0 amalgamation, vendored under third_party/sqlite (public domain).
add_library(kantoku_sqlite STATIC third_party/sqlite/sqlite3.c)
target_include_directories(kantoku_sqlite SYSTEM PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/third_party/sqlite")
target_compile_definitions(kantoku_sqlite PRIVATE
  SQLITE_THREADSAFE=1 SQLITE_OMIT_LOAD_EXTENSION SQLITE_DQS=0)
set_target_properties(kantoku_sqlite PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(kantoku_core PUBLIC kantoku_sqlite)
target_link_libraries(kantoku_core PUBLIC ${KANTOKU_JSON_TARGET})
target_compile_features(kantoku_core PUBLIC cxx_std_20)
target_compile_definitions(kantoku_core PUBLIC KANTOKU_VERSION="${PROJECT_VERSION}")
set_target_properties(kantoku_core PROPERTIES POSITION_INDEPENDENT_CODE ON)
if(WIN32)
  target_link_libraries(kantoku_core PUBLIC winhttp advapi32 shell32 ws2_32)
else()
  find_package(Threads REQUIRED)
  find_package(CURL REQUIRED)
  target_link_libraries(kantoku_core PUBLIC Threads::Threads CURL::libcurl
                                               ${CMAKE_DL_LIBS})
endif()

# Bundled tool plugin: built as a standalone shared library and discovered by
# PluginHost from <exe-dir>/plugins/comfyui/plugin.json.
add_library(kantoku_plugin_comfyui SHARED
  src/plugins/comfyui/comfyui_plugin.cpp
)
target_link_libraries(kantoku_plugin_comfyui PRIVATE kantoku_core)
target_compile_features(kantoku_plugin_comfyui PRIVATE cxx_std_20)
set_target_properties(kantoku_plugin_comfyui PROPERTIES
  OUTPUT_NAME "comfyui"
  PREFIX ""
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/plugins/comfyui"
  LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/plugins/comfyui"
  ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/plugins/comfyui"
)
add_custom_command(TARGET kantoku_plugin_comfyui POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          "${CMAKE_CURRENT_SOURCE_DIR}/src/plugins/comfyui/plugin.json"
          "$<TARGET_FILE_DIR:kantoku_plugin_comfyui>/plugin.json"
  COMMENT "Staging ComfyUI plugin manifest"
)

add_library(kantoku_tui STATIC
  src/tui/screen.cpp
  src/tui/ansi.cpp
  src/tui/input.cpp
  src/tui/model.cpp
  src/tui/commands.cpp
  src/tui/overlay.cpp
  src/tui/app.cpp
  src/tui/renderer.cpp
  src/tui/local_host.cpp
  src/tui/tui.cpp
)
if(WIN32)
  target_sources(kantoku_tui PRIVATE src/tui/terminal_windows.cpp)
else()
  target_sources(kantoku_tui PRIVATE src/tui/terminal_posix.cpp)
endif()
target_include_directories(kantoku_tui PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(kantoku_tui PUBLIC kantoku_core)
target_compile_features(kantoku_tui PUBLIC cxx_std_20)

if(KANTOKU_ENABLE_PTY)
  message(STATUS "KANTOKU_ENABLE_PTY=ON (kantoku_core remains PTY-independent)")
  if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/pty/CMakeLists.txt")
    add_subdirectory(src/pty)
  endif()
endif()

# Built-in provider definitions live in config/builtin-providers.json. Embed
# the file at build time so the definitions are JSON-driven and always
# available to the binaries; a copy in the user config dir can override it.
set(KANTOKU_BUILTIN_PROVIDERS_JSON
    "${CMAKE_CURRENT_SOURCE_DIR}/config/builtin-providers.json")
set(KANTOKU_BUILTIN_PROVIDERS_CPP
    "${CMAKE_CURRENT_BINARY_DIR}/generated/builtin_providers_json.cpp")
add_custom_command(
  OUTPUT "${KANTOKU_BUILTIN_PROVIDERS_CPP}"
  COMMAND ${CMAKE_COMMAND}
          -DINPUT=${KANTOKU_BUILTIN_PROVIDERS_JSON}
          -DOUTPUT=${KANTOKU_BUILTIN_PROVIDERS_CPP}
          -P "${CMAKE_CURRENT_SOURCE_DIR}/src/core/catalog/embed_builtin_providers.cmake"
  DEPENDS "${KANTOKU_BUILTIN_PROVIDERS_JSON}"
          "${CMAKE_CURRENT_SOURCE_DIR}/src/core/catalog/embed_builtin_providers.cmake"
  COMMENT "Embedding built-in provider definitions"
  VERBATIM)

set(KANTOKU_CATALOG_LOADERS_JSON
    "${CMAKE_CURRENT_SOURCE_DIR}/config/catalog-loaders.json")
set(KANTOKU_CATALOG_LOADERS_CPP
    "${CMAKE_CURRENT_BINARY_DIR}/generated/default_catalog_loaders_json.cpp")
add_custom_command(
  OUTPUT "${KANTOKU_CATALOG_LOADERS_CPP}"
  COMMAND ${CMAKE_COMMAND}
          -DINPUT=${KANTOKU_CATALOG_LOADERS_JSON}
          -DOUTPUT=${KANTOKU_CATALOG_LOADERS_CPP}
          -DINCLUDE=core/catalog/default_catalog_loaders.h
          -DFUNCTION=default_catalog_loaders_json
          -P "${CMAKE_CURRENT_SOURCE_DIR}/src/core/catalog/embed_builtin_providers.cmake"
  DEPENDS "${KANTOKU_CATALOG_LOADERS_JSON}"
          "${CMAKE_CURRENT_SOURCE_DIR}/src/core/catalog/embed_builtin_providers.cmake"
  COMMENT "Embedding default catalog loader definitions"
  VERBATIM)

# Catalog core is built as its own static library (with the platform layer it
# needs) so it stays independent from concurrent work on kantoku_core.
add_library(kantoku_catalog_core STATIC
  ${KANTOKU_PLATFORM_SOURCES}
  src/core/exec/text.cpp
  src/core/catalog/builtin_providers.cpp
  src/core/catalog/catalog_schema.cpp
  src/core/catalog/catalog_core_loader.cpp
  src/core/catalog/catalog_core_store.cpp
  "${KANTOKU_BUILTIN_PROVIDERS_CPP}"
  "${KANTOKU_CATALOG_LOADERS_CPP}"
)
target_include_directories(kantoku_catalog_core PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
target_link_libraries(kantoku_catalog_core PUBLIC ${KANTOKU_JSON_TARGET})
target_compile_features(kantoku_catalog_core PUBLIC cxx_std_20)
if(WIN32)
  target_link_libraries(kantoku_catalog_core PUBLIC winhttp advapi32 shell32)
else()
  find_package(Threads REQUIRED)
  find_package(CURL REQUIRED)
  target_link_libraries(kantoku_catalog_core PUBLIC Threads::Threads CURL::libcurl)
endif()

# The RPC bridge exposes the catalog (catalog.* methods), so the core links the
# catalog library. Both libraries bundle the same platform sources; the linker
# only pulls one copy of each object.
target_link_libraries(kantoku_core PUBLIC kantoku_catalog_core)

# Dedicated catalog loader program for RitOnchain/awesome-free-ai-apis.
# Links the catalog core only; never the GUI.
add_library(awesome_free_ai_apis_adapter STATIC
  tools/awesome-free-ai-apis/adapter.cpp
)
target_include_directories(awesome_free_ai_apis_adapter PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/tools/awesome-free-ai-apis"
)
target_link_libraries(awesome_free_ai_apis_adapter PUBLIC kantoku_catalog_core)

add_executable(awesome-free-ai-apis
  tools/awesome-free-ai-apis/main.cpp
)
target_link_libraries(awesome-free-ai-apis PRIVATE awesome_free_ai_apis_adapter)

# Dedicated catalog loader program for nejib1/Free-LLM.
add_library(free_llm_list_adapter STATIC
  tools/free-llm-list/free_llm_adapter.cpp
)
target_include_directories(free_llm_list_adapter PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/tools/free-llm-list"
)
target_link_libraries(free_llm_list_adapter PUBLIC kantoku_catalog_core)

add_executable(free-llm-list
  tools/free-llm-list/main.cpp
)
target_link_libraries(free-llm-list PRIVATE free_llm_list_adapter)

add_executable(predefined-ai-apis
  tools/predefined-ai-apis/main.cpp
)
target_link_libraries(predefined-ai-apis PRIVATE kantoku_catalog_core)

add_executable(kantoku-cli
  src/cli/main.cpp
  src/cli/rpc_mode.cpp
  src/cli/mcp_mode.cpp
)
target_link_libraries(kantoku-cli PRIVATE kantoku_tui)

# `ktk`: short launcher that always starts the TUI (`ktk` == `kantoku-cli tui`).
add_executable(ktk
  src/cli/main.cpp
  src/cli/rpc_mode.cpp
  src/cli/mcp_mode.cpp
)
target_compile_definitions(ktk PRIVATE KANTOKU_CLI_DEFAULT_TUI=1)
target_link_libraries(ktk PRIVATE kantoku_tui)

# The builtin-providers catalog loader reads this file from {app_dir}.
foreach(_loader_host kantoku-cli ktk)
  add_custom_command(TARGET ${_loader_host} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/config/builtin-providers.json"
            "$<TARGET_FILE_DIR:${_loader_host}>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/config/local-llm-apis.json"
            "$<TARGET_FILE_DIR:${_loader_host}>")
endforeach()

# Stage bundled plugins next to CLI hosts.
foreach(_plugin_host kantoku-cli ktk)
  if(TARGET kantoku_plugin_comfyui)
    add_dependencies(${_plugin_host} kantoku_plugin_comfyui)
    add_custom_command(TARGET ${_plugin_host} POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_directory
              "$<TARGET_FILE_DIR:kantoku_plugin_comfyui>"
              "$<TARGET_FILE_DIR:${_plugin_host}>/plugins/comfyui")
  endif()
endforeach()

if(KANTOKU_ENABLE_GUI)
  add_subdirectory(src/gui)
endif()

enable_testing()

set(KANTOKU_CORE_TEST_SOURCES
  tests/main.cpp
  tests/test_exec.cpp
  tests/test_platform.cpp
  tests/test_json.cpp
  tests/test_task.cpp
  tests/test_session.cpp
)
if(WIN32)
  list(APPEND KANTOKU_CORE_TEST_SOURCES tests/test_exec_windows.cpp)
endif()
add_executable(kantoku_tests ${KANTOKU_CORE_TEST_SOURCES})
target_link_libraries(kantoku_tests PRIVATE kantoku_core)
target_compile_definitions(kantoku_tests PRIVATE
  KANTOKU_TEST_TEMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/test-tmp"
)
add_test(kantoku_tests
  ${CMAKE_COMMAND}
    -DKANTOKU_TEST_BINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}
    -DKANTOKU_TEST_EXE=kantoku_tests
    -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_tests.cmake)

add_executable(kantoku_task_tests
  tests/test_task.cpp
  tests/test_task_main.cpp
)
target_link_libraries(kantoku_task_tests PRIVATE kantoku_core)
target_compile_definitions(kantoku_task_tests PRIVATE
  KANTOKU_TEST_TEMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/task-test-tmp"
)
add_test(NAME kantoku_task_tests COMMAND kantoku_task_tests)

if(KANTOKU_ENABLE_PTY)
  add_executable(kantoku_pty_tests
    tests/test_pty.cpp
  )
  target_link_libraries(kantoku_pty_tests PRIVATE kantoku_pty)
  target_compile_definitions(kantoku_pty_tests PRIVATE
    KANTOKU_ENABLE_PTY=1
  )
  add_test(NAME kantoku_pty_tests COMMAND kantoku_pty_tests)
endif()

add_executable(kantoku_llm_tests
  tests/test_llm.cpp
)
target_link_libraries(kantoku_llm_tests PRIVATE kantoku_core)
target_compile_definitions(kantoku_llm_tests PRIVATE KANTOKU_LLM_TEST_STANDALONE)
add_test(NAME kantoku_llm_tests COMMAND kantoku_llm_tests)

add_executable(kantoku_recall_tests
  tests/test_recall.cpp
)
target_link_libraries(kantoku_recall_tests PRIVATE kantoku_core)
target_compile_definitions(kantoku_recall_tests PRIVATE
  KANTOKU_TEST_TEMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/recall-test-tmp"
)
add_test(NAME kantoku_recall_tests COMMAND kantoku_recall_tests)

add_executable(kantoku_agent_tests
  tests/test_agent.cpp
  tests/test_agent_main.cpp
)
target_link_libraries(kantoku_agent_tests PRIVATE kantoku_core)
target_compile_definitions(kantoku_agent_tests PRIVATE
  KANTOKU_TEST_TEMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/agent-test-tmp"
)
add_test(NAME kantoku_agent_tests COMMAND kantoku_agent_tests)

add_library(kantoku_test_plugin SHARED
  tests/plugin_test_dll.cpp
)
target_include_directories(kantoku_test_plugin PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
target_link_libraries(kantoku_test_plugin PRIVATE ${KANTOKU_JSON_TARGET})
target_compile_features(kantoku_test_plugin PRIVATE cxx_std_20)

add_executable(kantoku_plugin_tests
  tests/test_plugins.cpp
)
target_link_libraries(kantoku_plugin_tests PRIVATE kantoku_core)
target_compile_definitions(kantoku_plugin_tests PRIVATE
  KANTOKU_TEST_TEMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/plugin-test-tmp"
  KANTOKU_TEST_PLUGIN_FILE="$<TARGET_FILE:kantoku_test_plugin>"
)
add_dependencies(kantoku_plugin_tests kantoku_test_plugin)
add_test(NAME kantoku_plugin_tests COMMAND kantoku_plugin_tests)

add_executable(kantoku_harness_tests
  tests/test_harness.cpp
  tests/test_harness_main.cpp
)
target_link_libraries(kantoku_harness_tests PRIVATE kantoku_core)
target_compile_definitions(kantoku_harness_tests PRIVATE
  KANTOKU_TEST_TEMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/harness-test-tmp"
)
add_test(NAME kantoku_harness_tests COMMAND kantoku_harness_tests)

add_executable(kantoku_topic_tests
  tests/test_topic.cpp
  tests/test_topic_main.cpp
)
target_link_libraries(kantoku_topic_tests PRIVATE kantoku_core)
target_compile_definitions(kantoku_topic_tests PRIVATE
  KANTOKU_TEST_TEMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/topic-test-tmp"
)
add_test(NAME kantoku_topic_tests COMMAND kantoku_topic_tests)

add_executable(kantoku_supervisor_tests
  tests/test_supervisor.cpp
  tests/test_supervisor_main.cpp
)
target_link_libraries(kantoku_supervisor_tests PRIVATE kantoku_core)
target_compile_definitions(kantoku_supervisor_tests PRIVATE
  KANTOKU_TEST_TEMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/supervisor-test-tmp"
  KANTOKU_TEST_COMFYUI_PLUGIN_DIR="$<TARGET_FILE_DIR:kantoku_plugin_comfyui>"
)
add_dependencies(kantoku_supervisor_tests kantoku_plugin_comfyui)
add_test(NAME kantoku_supervisor_tests COMMAND kantoku_supervisor_tests)

add_executable(kantoku_hancho_tests
  tests/test_hancho_bridge.cpp
)
target_link_libraries(kantoku_hancho_tests PRIVATE kantoku_core)
target_compile_definitions(kantoku_hancho_tests PRIVATE
  KANTOKU_TEST_TEMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/hancho-test-tmp"
)
add_test(NAME kantoku_hancho_tests COMMAND kantoku_hancho_tests)

add_executable(kantoku_rpc_tests
  tests/test_rpc.cpp
)
target_link_libraries(kantoku_rpc_tests PRIVATE kantoku_core)
target_compile_definitions(kantoku_rpc_tests PRIVATE
  KANTOKU_TEST_TEMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/rpc-test-tmp"
  KANTOKU_FAKE_LOADER_EXE="$<TARGET_FILE:kantoku_catalog_fake_loader>"
)
add_dependencies(kantoku_rpc_tests kantoku_catalog_fake_loader)
add_test(NAME kantoku_rpc_tests COMMAND kantoku_rpc_tests)

add_executable(kantoku_mcp_mock_server
  tests/test_mcp_mock_server.cpp
)
target_link_libraries(kantoku_mcp_mock_server PRIVATE kantoku_core)

add_executable(kantoku_mcp_tests
  tests/test_mcp.cpp
)
target_link_libraries(kantoku_mcp_tests PRIVATE kantoku_core)
target_compile_definitions(kantoku_mcp_tests PRIVATE
  KANTOKU_TEST_TEMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/mcp-test-tmp"
)
add_dependencies(kantoku_mcp_tests kantoku_mcp_mock_server)
add_test(NAME kantoku_mcp_tests COMMAND kantoku_mcp_tests)

add_executable(kantoku_mcp_server_tests
  tests/test_mcp_server.cpp
)
target_link_libraries(kantoku_mcp_server_tests PRIVATE kantoku_core)
target_compile_definitions(kantoku_mcp_server_tests PRIVATE
  KANTOKU_TEST_TEMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/mcp-server-test-tmp"
)
add_dependencies(kantoku_mcp_server_tests kantoku-cli)
add_test(NAME kantoku_mcp_server_tests COMMAND kantoku_mcp_server_tests)

add_executable(kantoku_project_tests
  tests/test_project.cpp
)
target_link_libraries(kantoku_project_tests PRIVATE kantoku_core)
target_compile_definitions(kantoku_project_tests PRIVATE
  KANTOKU_TEST_TEMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/project-test-tmp"
)
add_test(NAME kantoku_project_tests COMMAND kantoku_project_tests)

# Replay evaluation tool for real session logs (design §4.4.2 / §9.4).
add_library(kantoku_replay STATIC
  tools/replay/replay.cpp
)
target_link_libraries(kantoku_replay PUBLIC kantoku_core)
target_include_directories(kantoku_replay PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/tools/replay"
)

add_executable(kantoku-replay
  tools/replay/main.cpp
)
target_link_libraries(kantoku-replay PRIVATE kantoku_replay)

add_executable(kantoku_router_tests
  tests/test_router.cpp
  tests/test_router_main.cpp
)
target_link_libraries(kantoku_router_tests PRIVATE kantoku_replay)
target_compile_definitions(kantoku_router_tests PRIVATE
  KANTOKU_TEST_TEMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/router-test-tmp"
)
add_test(NAME kantoku_router_tests COMMAND kantoku_router_tests)

add_executable(kantoku_tui_tests
  tests/test_tui.cpp
  tests/test_tui_main.cpp
)
target_link_libraries(kantoku_tui_tests PRIVATE kantoku_tui)
target_compile_definitions(kantoku_tui_tests PRIVATE
  KANTOKU_TEST_TEMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/tui-test-tmp"
)
add_test(NAME kantoku_tui_tests COMMAND kantoku_tui_tests)

add_executable(kantoku_catalog_fake_loader
  tests/catalog_fake_loader.cpp
)

add_executable(kantoku_catalog_core_tests
  tests/test_catalog_core.cpp
)
target_link_libraries(kantoku_catalog_core_tests PRIVATE
  kantoku_catalog_core
  awesome_free_ai_apis_adapter
  free_llm_list_adapter
)
target_compile_definitions(kantoku_catalog_core_tests PRIVATE
  KANTOKU_TEST_TEMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/catalog-core-test-tmp"
  KANTOKU_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures"
  KANTOKU_FAKE_LOADER_EXE="$<TARGET_FILE:kantoku_catalog_fake_loader>"
  KANTOKU_AWESOME_LOADER_EXE="$<TARGET_FILE:awesome-free-ai-apis>"
)
add_dependencies(kantoku_catalog_core_tests
  kantoku_catalog_fake_loader
  awesome-free-ai-apis
)
add_test(NAME kantoku_catalog_core_tests COMMAND kantoku_catalog_core_tests)

add_executable(kantoku_proxy_tests
  tests/test_proxy.cpp
)
target_link_libraries(kantoku_proxy_tests PRIVATE kantoku_core)
add_test(NAME kantoku_proxy_tests COMMAND kantoku_proxy_tests)

# Data-driven regression suite: a Python runner over JSON cases, plus a small
# C++ probe that drives real core components (tests/regression/README.md).
find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
  add_executable(kantoku_regress_probe
    tests/regression/probe_main.cpp
  )
  target_link_libraries(kantoku_regress_probe PRIVATE kantoku_core)

  add_test(NAME kantoku_regression
    COMMAND Python3::Interpreter
      tests/regression/run_regression.py
      --build-dir ${CMAKE_BINARY_DIR}
      --config $<CONFIG>)
  set_tests_properties(kantoku_regression PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
endif()
