/*
  Copyright (c) 2026, MariaDB plc.

  This program is free software; you can redistribute it and/or modify
  it under the terms of the GNU General Public License, version 2.0,
  as published by the Free Software Foundation.

  This program is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License, version 2.0, for more details.

  You should have received a copy of the GNU General Public License
  along with this program; if not, write to the Free Software
  Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
*/

// LLVMFuzzerInitialize of every target of fuzz/ (MRSD_ADD_FUZZER).

#include "test/helpers.h"  // init_test_logger, from the test-helpers library

// The logger registry the daemon's code logs through, with nothing below
// fatal written: without one, the first log_debug() dereferences a null
// registry.
extern "C" int LLVMFuzzerInitialize(int *, char ***) {
  init_test_logger(
      {"http_common", "http_server", "io", "mrs_db", "mrs_endpoint",
       "mrs_helper", "mrs_json", "mariadb_rest_service"},
      "", "", "fatal");
  return 0;
}
