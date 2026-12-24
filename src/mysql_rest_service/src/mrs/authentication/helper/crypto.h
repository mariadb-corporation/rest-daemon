/*
  Copyright (c) 2023, 2026, Oracle and/or its affiliates.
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

#ifndef ROUTER_SRC_REST_MRS_SRC_MRS_AUTHENTICATION_HELPER_SCRAM_CRYPTO_H_
#define ROUTER_SRC_REST_MRS_SRC_MRS_AUTHENTICATION_HELPER_SCRAM_CRYPTO_H_

#include <cstdint>
#include <string>

namespace mrs {
namespace authentication {

std::string crypto_hmac(const std::string &key, const std::string &data);
std::string crypto_xor(const std::string &key, const std::string &data);
std::string crypto_sha256(const std::string &data);
// restd: PBKDF2-HMAC-SHA256 with a 32 byte result, empty on failure
std::string crypto_pbkdf2_sha256(const char *password, size_t password_length,
                                 const std::string &salt, uint64_t iterations);
// restd: SCRAM-SHA-256's StoredKey of a password, SHA256(HMAC(PBKDF2(
// password), "Client Key")), as `auth_string` stores it; empty on failure
std::string crypto_scram_stored_key(const char *password,
                                    size_t password_length,
                                    const std::string &salt,
                                    uint64_t iterations);
// restd: compares in a time that doesn't depend on where they differ
bool crypto_equal(const std::string &a, const std::string &b);
// restd: whether a SCRAM-SHA-256 ClientProof proves the password whose
// StoredKey is `stored_key`, for `auth_message`: the proof must be as long as
// the ClientSignature (crypto_xor() takes inputs of any length)
bool crypto_scram_proof_matches(const std::string &stored_key,
                                const std::string &auth_message,
                                const std::string &client_proof);

}  // namespace authentication
}  // namespace mrs

#endif  // ROUTER_SRC_REST_MRS_SRC_MRS_AUTHENTICATION_HELPER_SCRAM_CRYPTO_H_
