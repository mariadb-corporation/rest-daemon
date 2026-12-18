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

# Sanitizers, named as MariaDB Shell's options: -DWITH_ASAN=ON,
# -DWITH_UBSAN=ON (both may be on) or -DWITH_TSAN=ON, for every target of the
# tree. The libraries from vcpkg, the MariaDB client library and the JIT
# executor library are not instrumented, which the sanitizers allow.
# Undefined behaviour aborts, so a test that hits it fails. A sanitizer build
# wants a build directory of its own; it is not for packages.
#
# Every executable of a sanitizer build carries the sanitizers' defaults
# (cmake/sanitizer_defaults.cc, added by MYSQL_ADD_EXECUTABLE), so that
# ctest, the functional suite and a binary run by hand behave alike.
# ASAN_OPTIONS, LSAN_OPTIONS, UBSAN_OPTIONS and TSAN_OPTIONS override them.

OPTION(WITH_ASAN "Build with AddressSanitizer" OFF)
OPTION(WITH_UBSAN "Build with UndefinedBehaviorSanitizer" OFF)
OPTION(WITH_TSAN "Build with ThreadSanitizer" OFF)

# -DWITH_FUZZERS=ON builds the libFuzzer targets of fuzz/ (LLVM's clang, not
# Xcode's, which ships no libFuzzer; needs WITH_UNIT_TESTS). It turns on
# AddressSanitizer and UndefinedBehaviorSanitizer and instruments the whole
# tree for coverage. Each target is a ctest test that runs MRSD_FUZZ_SECONDS.
OPTION(WITH_FUZZERS
  "Build the libFuzzer targets (clang; implies WITH_ASAN and WITH_UBSAN)" OFF)
SET(MRSD_FUZZ_SECONDS 10 CACHE STRING
  "How long each fuzz test runs, in seconds")
# More than 0: each fuzz test runs that many fuzzing processes (libFuzzer's
# -fork), for the long runs
SET(MRSD_FUZZ_JOBS 0 CACHE STRING
  "Fuzzing processes per fuzz test (libFuzzer -fork); 0: one, in-process")
IF(WITH_FUZZERS)
  IF(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    MESSAGE(FATAL_ERROR
      "WITH_FUZZERS needs LLVM's clang (libFuzzer), not ${CMAKE_CXX_COMPILER_ID}")
  ENDIF()
  IF(NOT WITH_UNIT_TESTS)
    MESSAGE(FATAL_ERROR "WITH_FUZZERS needs WITH_UNIT_TESTS")
  ENDIF()
  SET(WITH_ASAN ON)
  SET(WITH_UBSAN ON)
  ADD_COMPILE_OPTIONS(-fsanitize=fuzzer-no-link)
ENDIF()

IF(WITH_TSAN AND WITH_ASAN)
  MESSAGE(FATAL_ERROR "WITH_TSAN and WITH_ASAN cannot be combined")
ENDIF()

# The sanitizers in use, empty without.
SET(MRSD_SANITIZERS)
IF(WITH_ASAN)
  LIST(APPEND MRSD_SANITIZERS address)
ENDIF()
IF(WITH_UBSAN)
  LIST(APPEND MRSD_SANITIZERS undefined)
ENDIF()
IF(WITH_TSAN)
  LIST(APPEND MRSD_SANITIZERS thread)
ENDIF()

IF(MRSD_SANITIZERS)
  IF(MSVC)
    IF(WITH_UBSAN OR WITH_TSAN)
      MESSAGE(FATAL_ERROR "MSVC has AddressSanitizer only (WITH_ASAN)")
    ENDIF()
    ADD_COMPILE_OPTIONS(/fsanitize=address)
    # /fsanitize=address and the run-time checks (/RTC1 of a Debug build)
    # are incompatible.
    FOREACH(_flags CMAKE_C_FLAGS_DEBUG CMAKE_CXX_FLAGS_DEBUG)
      STRING(REGEX REPLACE "/RTC[1csu]*" "" ${_flags} "${${_flags}}")
    ENDFOREACH()
  ELSEIF(NOT MY_COMPILER_IS_GNU_OR_CLANG)
    MESSAGE(FATAL_ERROR "The sanitizers need clang or GCC")
  ELSE()
    LIST(JOIN MRSD_SANITIZERS "," _mrsd_sanitize)
    MESSAGE(STATUS "Sanitizers: ${_mrsd_sanitize}")
    ADD_COMPILE_OPTIONS(-fsanitize=${_mrsd_sanitize} -fno-omit-frame-pointer)
    ADD_LINK_OPTIONS(-fsanitize=${_mrsd_sanitize})
    IF(WITH_UBSAN)
      ADD_COMPILE_OPTIONS(-fno-sanitize-recover=undefined)
    ENDIF()
  ENDIF()
ENDIF()

# The sanitizers' defaults for an executable; empty without a sanitizer.
SET(MRSD_SANITIZER_DEFAULTS_SOURCE)
IF(MRSD_SANITIZERS AND NOT MSVC)
  SET(MRSD_SANITIZER_DEFAULTS_SOURCE
    "${CMAKE_SOURCE_DIR}/cmake/sanitizer_defaults.cc")
ENDIF()
