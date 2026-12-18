# Copyright (c) 2017, 2026, Oracle and/or its affiliates.
# Copyright (c) 2026, MariaDB plc.
#
# This program is free software; you can redistribute it and/or modify
# it under the terms of the GNU General Public License, version 2.0,
# as published by the Free Software Foundation.
#
# This program is designed to work with certain software (including
# but not limited to OpenSSL) that is licensed under separate terms,
# as designated in a particular file or component or in included license
# documentation.  The authors of MySQL and, with respect to its
# modifications and additions, MariaDB plc hereby grant you an additional
# permission to link the program and your derivative works with the
# separately licensed software that they have either included with
# the program or referenced in the documentation.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program; if not, write to the Free Software
# Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA

# restd: the libFuzzer targets of a WITH_FUZZERS build (cmake/sanitizers.cmake
# compiles the whole tree with -fsanitize=fuzzer-no-link and the
# sanitizers). Upstream probed for old LLVM versions and set LIBFUZZER_* flags
# per target; the targets that still use IF(LIBFUZZER_COMPILE_FLAGS) (the
# mysql_protocol ones, which only the mock server's code needs) stay unbuilt.

# LIBFUZZER_ADD_TEST(<target> [INITIAL_CORPUS_DIR <dir>]... [DICT <file>]
#                    [MAX_LEN <bytes>])
#
# Links the executable <target> with libFuzzer and registers it as a ctest
# test (label fuzz) that runs for MRSD_FUZZ_SECONDS (in MRSD_FUZZ_JOBS
# processes, if set) from the corpus in the
# build directory (corpus/<target>, kept between runs: what earlier runs
# found) and the given initial corpus directories. A failing input is written
# to artifacts/<target>/; running the target on that file reproduces it.
FUNCTION(LIBFUZZER_ADD_TEST TARGET)
  CMAKE_PARSE_ARGUMENTS(ARG "" "DICT;MAX_LEN" "INITIAL_CORPUS_DIR" ${ARGN})
  IF(NOT ARG_MAX_LEN)
    SET(ARG_MAX_LEN 65536)
  ENDIF()

  TARGET_LINK_OPTIONS(${TARGET} PRIVATE -fsanitize=fuzzer)

  SET(_corpus "${CMAKE_CURRENT_BINARY_DIR}/corpus/${TARGET}")
  SET(_artifacts "${CMAKE_CURRENT_BINARY_DIR}/artifacts/${TARGET}")
  FILE(MAKE_DIRECTORY "${_corpus}" "${_artifacts}")

  SET(_args -max_total_time=${MRSD_FUZZ_SECONDS} -timeout=10
    -max_len=${ARG_MAX_LEN} -artifact_prefix=${_artifacts}/)
  IF(ARG_DICT)
    LIST(APPEND _args -dict=${ARG_DICT})
  ENDIF()
  IF(MRSD_FUZZ_JOBS GREATER 0)
    LIST(APPEND _args -fork=${MRSD_FUZZ_JOBS})
  ENDIF()
  ADD_TEST(NAME ${TARGET}
    COMMAND ${TARGET} ${_args} "${_corpus}" ${ARG_INITIAL_CORPUS_DIR})
  SET(_env)
  IF(APPLE)
    # Homebrew's LLVM: libFuzzer's own corpus handling trips the container
    # overflow check
    LIST(APPEND _env "ASAN_OPTIONS=detect_container_overflow=0")
  ENDIF()
  MATH(EXPR _timeout "${MRSD_FUZZ_SECONDS} + 300")
  SET_TESTS_PROPERTIES(${TARGET} PROPERTIES
    LABELS fuzz
    TIMEOUT ${_timeout}
    ENVIRONMENT "${_env}")
  IF(MRSD_FUZZ_JOBS GREATER 0)
    # -fork exits with the child's wait status, of which the exit code keeps
    # only the low byte: a crash or timeout (70 << 8) exits 0. Its last line
    # names the status.
    SET_TESTS_PROPERTIES(${TARGET} PROPERTIES
      FAIL_REGULAR_EXPRESSION "INFO: exiting: [1-9]")
  ENDIF()
ENDFUNCTION()
