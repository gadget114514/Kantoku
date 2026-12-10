if(NOT DEFINED KANTOKU_TEST_BINARY_DIR)
  message(FATAL_ERROR "KANTOKU_TEST_BINARY_DIR is not defined")
endif()
if(NOT DEFINED KANTOKU_TEST_EXE)
  message(FATAL_ERROR "KANTOKU_TEST_EXE is not defined")
endif()

set(executable_name "${KANTOKU_TEST_EXE}")
if(WIN32 AND NOT executable_name MATCHES "\\.exe$")
  string(APPEND executable_name ".exe")
endif()

set(configuration_type "${CTEST_CONFIGURATION_TYPE}")
if((NOT DEFINED configuration_type OR configuration_type STREQUAL "") AND
   DEFINED ENV{CTEST_CONFIGURATION_TYPE})
  set(configuration_type "$ENV{CTEST_CONFIGURATION_TYPE}")
endif()

set(candidates)
if(NOT configuration_type STREQUAL "")
  list(APPEND candidates
    "${KANTOKU_TEST_BINARY_DIR}/${configuration_type}/${executable_name}")
endif()
list(APPEND candidates
  "${KANTOKU_TEST_BINARY_DIR}/Debug/${executable_name}"
  "${KANTOKU_TEST_BINARY_DIR}/Release/${executable_name}"
  "${KANTOKU_TEST_BINARY_DIR}/RelWithDebInfo/${executable_name}"
  "${KANTOKU_TEST_BINARY_DIR}/MinSizeRel/${executable_name}"
  "${KANTOKU_TEST_BINARY_DIR}/${executable_name}")

set(executable_path "")
foreach(candidate IN LISTS candidates)
  if(EXISTS "${candidate}")
    set(executable_path "${candidate}")
    break()
  endif()
endforeach()

if(executable_path STREQUAL "")
  message(FATAL_ERROR "kantoku test executable not found in ${KANTOKU_TEST_BINARY_DIR}")
endif()

execute_process(
  COMMAND "${executable_path}"
  RESULT_VARIABLE test_result)

if(NOT test_result EQUAL 0)
  message(FATAL_ERROR "kantoku tests failed with exit code ${test_result}")
endif()
