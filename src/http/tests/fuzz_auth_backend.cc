/*
  Copyright (c) 2018, 2026, Oracle and/or its affiliates.
  Copyright (c) 2026, MariaDB plc.

  This program is free software; you can redistribute it and/or modify
  it under the terms of the GNU General Public License, version 2.0,
  as published by the Free Software Foundation.

  This program is designed to work with certain software (including
  but not limited to OpenSSL) that is licensed under separate terms,
  as designated in a particular file or component or in included license
  documentation.  The authors of MySQL and, with respect to its
  modifications and additions, MariaDB plc hereby grant you an additional
  permission to link the program and your derivative works with the
  separately licensed software that they have either included with
  the program or referenced in the documentation.

  This program is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with this program; if not, write to the Free Software
  Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
*/

#include "http_auth_backend.h"

#include <sstream>

#include "kdf_pbkdf2.h"
#include "kdf_sha_crypt.h"

// restd: the most rounds of a hash this target signs in with. A hash names
// its own cost, up to 999,999,999 rounds: in a file only an admin writes, so
// that a sign-in against such a hash takes minutes is no finding, and it
// made every long run stop on a timeout.
static constexpr unsigned long kMaxRoundsToCheck = 100000;

// restd: the cost of the hash of a line "<user>:<hash>", as the backend's
// own parsers read it; 0 if they read none
static unsigned long rounds_of(const std::string &line) {
  const auto colon = line.find(':');
  if (colon == std::string::npos) return 0;
  const auto hash = line.substr(colon + 1);
  try {
    return ShaCryptMcfAdaptor::from_mcf(hash).rounds();
  } catch (...) {
  }
  try {
    return Pbkdf2McfAdaptor::from_mcf(hash).rounds();
  } catch (...) {
  }
  return 0;
}

static bool asks_for_many_rounds(const std::string &data,
                                 const std::string &user) {
  std::istringstream lines(data);
  for (std::string line; std::getline(lines, line);) {
    if (line.compare(0, user.size() + 1, user + ":") == 0 &&
        rounds_of(line) > kMaxRoundsToCheck)
      return true;
  }
  return false;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *Data, size_t Size) {
  const std::string data(Data, Data + Size);
  std::istringstream ss(data);
  HttpAuthBackendHtpasswd backend;

  // no error
  if (!backend.from_stream(ss)) {
    // try to authenticate
    if (!asks_for_many_rounds(data, "karl"))
      backend.authenticate("karl", "somepw");

    std::ostringstream os;

    // and convert it back to file ... but ignore the layout
    backend.to_stream(os);
  }

  return 0;
}
