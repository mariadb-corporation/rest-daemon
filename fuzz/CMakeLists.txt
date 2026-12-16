# Copyright (c) 2026, MariaDB plc.
#
# This program is free software; you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation; version 2 of the License.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program; if not, write to the Free Software
# Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1335 USA

# The libFuzzer targets of a WITH_FUZZERS build (docs/fuzzing-plan.md). Each
# is a ctest test, label fuzz (cmake/fuzzer.cmake). Their seed inputs are in
# corpus/<target>/, their dictionaries in dict/.

# MRSD_ADD_FUZZER(<target> [LINK_LIBRARIES ...] [INCLUDE_DIRECTORIES ...]
#                 [DICT <file>] [MAX_LEN <bytes>])
FUNCTION(MRSD_ADD_FUZZER TARGET)
  CMAKE_PARSE_ARGUMENTS(ARG "" "DICT;MAX_LEN"
    "LINK_LIBRARIES;INCLUDE_DIRECTORIES" ${ARGN})
  MYSQL_ADD_EXECUTABLE(${TARGET} ${TARGET}.cc
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/runtime_output_directory
    SKIP_INSTALL)
  TARGET_INCLUDE_DIRECTORIES(${TARGET} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR} ${ARG_INCLUDE_DIRECTORIES})
  # test-helpers: init_test_logger() (fuzz_util.h); it needs GoogleTest
  TARGET_LINK_LIBRARIES(${TARGET} PRIVATE ${ARG_LINK_LIBRARIES} test-helpers
    harness-library ${GTEST_LIBRARIES})

  SET(_extra)
  IF(ARG_DICT)
    LIST(APPEND _extra DICT ${CMAKE_CURRENT_SOURCE_DIR}/dict/${ARG_DICT})
  ENDIF()
  IF(ARG_MAX_LEN)
    LIST(APPEND _extra MAX_LEN ${ARG_MAX_LEN})
  ENDIF()
  LIBFUZZER_ADD_TEST(${TARGET}
    INITIAL_CORPUS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/corpus/${TARGET}
    ${_extra})
ENDFUNCTION()

# --- HTTP --------------------------------------------------------------------

SET(_http_includes
  ${PROJECT_SOURCE_DIR}/src/http/src
  ${PROJECT_SOURCE_DIR}/src/http/tests  # server_connection_driver.h
  $<TARGET_PROPERTY:http_server_lib,INCLUDE_DIRECTORIES>)

MRSD_ADD_FUZZER(http_request_fuzz
  LINK_LIBRARIES http_server_lib http_common harness-library cno
  INCLUDE_DIRECTORIES ${_http_includes}
  DICT http.dict
  MAX_LEN 16384)

MRSD_ADD_FUZZER(uri_fuzz
  LINK_LIBRARIES mysql_rest_service http_common harness-library
  INCLUDE_DIRECTORIES ${_http_includes}
    ${PROJECT_SOURCE_DIR}/src/mysql_rest_service/src
    $<TARGET_PROPERTY:mysql_rest_service_impl,INCLUDE_DIRECTORIES>
  MAX_LEN 4096)

# --- REST service ------------------------------------------------------------

SET(_mrs_includes
  ${PROJECT_SOURCE_DIR}/src/mysql_rest_service/src
  ${PROJECT_SOURCE_DIR}/src/mysql_rest_service/tests
  $<TARGET_PROPERTY:mysql_rest_service_impl,INCLUDE_DIRECTORIES>
  ${GMOCK_INCLUDE_DIRS})

# as the REST service's own code and its unit tests
ADD_DEFINITIONS(-DRAPIDJSON_HAS_STDSTRING=1)

MRSD_ADD_FUZZER(auth_fuzz
  LINK_LIBRARIES mysql_rest_service harness-library extra::rapidjson
  INCLUDE_DIRECTORIES ${_mrs_includes}
  DICT auth.dict
  MAX_LEN 8192)

# test_mrs_object_utils.h, the unit tests' object builder, needs GoogleTest
MRSD_ADD_FUZZER(filter_object_fuzz
  LINK_LIBRARIES mysql_rest_service harness-library extra::rapidjson
    ${GTEST_LIBRARIES}
  INCLUDE_DIRECTORIES ${_mrs_includes}
  DICT filter_object.dict
  MAX_LEN 8192)
