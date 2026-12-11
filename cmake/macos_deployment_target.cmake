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

# The oldest macOS the packages support. Without it every component takes the
# version of the machine that builds it: the compilers stamp that version as the
# minimum into each binary, and macOS will not start a program stamped with a
# newer one. A runner image update then raises the minimum with no change here.
#
# mariadb-restd supports the two latest macOS releases, like MariaDB Shell
# (its cmake/macos_deployment_target.cmake), so this is the older of the two.
# Raise it when a new macOS ships, together with the macOS runners of
# .github/workflows/verify-packages.yml, which test the packages on each
# supported release, and tools/release/verify_package.sh reads it from here.
#
# It must be settled before PROJECT(): bootstrap_vcpkg.cmake sets up the vcpkg
# toolchain, which builds the ports at the PROJECT() call, and the JIT executor
# library is built at configure time. -DCMAKE_OSX_DEPLOYMENT_TARGET=<ver>, or
# the MACOSX_DEPLOYMENT_TARGET environment variable, overrides it.

SET(MRSD_MACOS_MIN_VERSION "15.0")

IF(NOT CMAKE_HOST_APPLE)
  RETURN()
ENDIF()

IF(NOT CMAKE_OSX_DEPLOYMENT_TARGET)
  IF(DEFINED ENV{MACOSX_DEPLOYMENT_TARGET}
     AND NOT "$ENV{MACOSX_DEPLOYMENT_TARGET}" STREQUAL "")
    SET(_mrsd_osx_target "$ENV{MACOSX_DEPLOYMENT_TARGET}")
  ELSE()
    SET(_mrsd_osx_target "${MRSD_MACOS_MIN_VERSION}")
  ENDIF()
  SET(CMAKE_OSX_DEPLOYMENT_TARGET "${_mrsd_osx_target}" CACHE STRING
    "Oldest macOS the build supports" FORCE)
ENDIF()

# The compilers vcpkg's ports run and GraalVM's native-image (the JIT executor
# library, cmake/bootstrap_jit_executor.cmake) read the environment, not this
# cache variable.
SET(ENV{MACOSX_DEPLOYMENT_TARGET} "${CMAKE_OSX_DEPLOYMENT_TARGET}")

MESSAGE(STATUS "macOS deployment target: ${CMAKE_OSX_DEPLOYMENT_TARGET}")
