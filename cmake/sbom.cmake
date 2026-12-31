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

# WITH_SBOM: write a CycloneDX SBOM of the package into the install tree
# (${ROUTER_INSTALL_DOCDIR}/sbom.cdx.json), so every package CPack makes
# carries it. The release build turns it on (tools/release/build_package.sh);
# the release publishes the same file next to each package.
#
# tools/release/sbom.py does the work, at install time, over the staged tree:
# what it lists is what the package holds. That makes this the last install
# rule, after the bundled runtime libraries and the VC++ runtime: it is
# included at the end of the top-level CMakeLists.txt, and install rules run
# in the order they were declared.
#
# Its inputs are what this build used: the vcpkg ports of the target triplet,
# the GraalVM and polyglot versions pinned in cmake/bootstrap_jit_executor.cmake
# and ext/polyglot/pom.xml, and the libraries in extra/. A missing input, or a
# native file in the package that no component accounts for, fails the
# install instead of leaving a gap in the SBOM.

OPTION(WITH_SBOM "Write a CycloneDX SBOM of the package into it" OFF)

IF(NOT WITH_SBOM)
  RETURN()
ENDIF()

IF(NOT WITH_VCPKG_TRIPLET OR NOT VCPKG_INSTALLED_DIR)
  MESSAGE(FATAL_ERROR "WITH_SBOM needs a vcpkg build (WITH_VCPKG_TRIPLET): "
    "the SBOM lists the libraries the package bundles from vcpkg's records")
ENDIF()

FIND_PACKAGE(Python3 3.9 COMPONENTS Interpreter)
IF(NOT Python3_Interpreter_FOUND)
  MESSAGE(FATAL_ERROR "WITH_SBOM: no Python 3.9+ to run tools/release/sbom.py")
ENDIF()

MESSAGE(STATUS "WITH_SBOM: the package gets ${ROUTER_INSTALL_DOCDIR}/sbom.cdx.json")

# The staged tree is DESTDIR + CMAKE_INSTALL_PREFIX: CPack's archive
# generators set the prefix to their staging directory, `cmake --install`
# with DESTDIR prepends it.
INSTALL(CODE "
  set(_sbom_root \"\${CMAKE_INSTALL_PREFIX}\")
  if(DEFINED ENV{DESTDIR} AND NOT \"\$ENV{DESTDIR}\" STREQUAL \"\")
    set(_sbom_root \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}\")
  endif()
  execute_process(
    COMMAND \"${Python3_EXECUTABLE}\" \"${CMAKE_SOURCE_DIR}/tools/release/sbom.py\"
      generate --root \"\${_sbom_root}\"
      --out \"${ROUTER_INSTALL_DOCDIR}/sbom.cdx.json\"
      --version \"${MRSD_VERSION}\"
      --source-dir \"${CMAKE_SOURCE_DIR}\"
      --vcpkg-installed \"${VCPKG_INSTALLED_DIR}\"
      --triplet \"${VCPKG_TARGET_TRIPLET}\"
    RESULT_VARIABLE _sbom_rc)
  if(NOT _sbom_rc EQUAL 0)
    message(FATAL_ERROR \"tools/release/sbom.py failed (\${_sbom_rc}): no SBOM\")
  endif()
" COMPONENT Router)
