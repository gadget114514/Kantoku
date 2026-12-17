set(KANTOKU_PTY_SOURCES
  vt_buffer.cpp
  ecode/TerminalBuffer.cpp
  ecode/TerminalEmulator.cpp
)

if(WIN32)
  list(APPEND KANTOKU_PTY_SOURCES terminal_host_windows.cpp)
else()
  list(APPEND KANTOKU_PTY_SOURCES pty_posix.cpp)
endif()

add_library(kantoku_pty STATIC ${KANTOKU_PTY_SOURCES})
target_include_directories(kantoku_pty PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/..")
target_compile_features(kantoku_pty PUBLIC cxx_std_20)
target_compile_definitions(kantoku_pty PUBLIC KANTOKU_ENABLE_PTY=1)

if(UNIX AND NOT APPLE)
  # openpty/forkpty live in libutil on glibc; musl ships them in libc.
  find_library(KANTOKU_UTIL_LIBRARY util)
  if(KANTOKU_UTIL_LIBRARY)
    target_link_libraries(kantoku_pty PUBLIC ${KANTOKU_UTIL_LIBRARY})
  endif()
endif()
if(NOT WIN32)
  find_package(Threads REQUIRED)
  target_link_libraries(kantoku_pty PUBLIC Threads::Threads)
endif()
