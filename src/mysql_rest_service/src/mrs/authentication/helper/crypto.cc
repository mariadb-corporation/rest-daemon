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

#include "mrs/authentication/helper/crypto.h"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>

#include <limits>

namespace mrs {
namespace authentication {

std::string crypto_hmac(const std::string &key, const std::string &data) {
  std::string output;
  output.resize(EVP_MAX_MD_SIZE);
  unsigned int len = output.length();

  if (nullptr == HMAC(EVP_sha256(), key.c_str(), static_cast<int>(key.length()),
                      reinterpret_cast<const uint8_t *>(data.c_str()),
                      data.length(), reinterpret_cast<uint8_t *>(output.data()),
                      &len))
    return {};

  output.resize(len);

  return output;
}

std::string crypto_xor(const std::string &key, const std::string &data) {
  auto min_length = std::min(key.length(), data.length());
  auto max_length = std::max(key.length(), data.length());
  std::string result(max_length, ' ');

  for (size_t i = 0; i < max_length; ++i) {
    if (i >= min_length) {
      if (i < data.length())
        result[i] = data[i];
      else
        result[i] = key[i];
      continue;
    }

    result[i] = static_cast<char>(key[i] ^ data[i]);
  }

  return result;
}

std::string crypto_sha256(const std::string &data) {
  auto md_context = EVP_MD_CTX_create();

  if (!md_context) return {};

  if (!static_cast<bool>(EVP_DigestInit_ex(md_context, EVP_sha256(), nullptr)))
    return {};

  bool ok = EVP_DigestUpdate(md_context, data.c_str(), data.length());

  unsigned char digest[EVP_MAX_MD_SIZE];
  unsigned int digest_length = sizeof(digest);
  if (ok) ok = EVP_DigestFinal_ex(md_context, digest, &digest_length);

  EVP_MD_CTX_destroy(md_context);
  return ok ? std::string(reinterpret_cast<char *>(digest), digest_length)
            : std::string{};
}

std::string crypto_pbkdf2_sha256(const char *password, size_t password_length,
                                 const std::string &salt, uint64_t iterations) {
  constexpr int k_int_max = std::numeric_limits<int>::max();
  if (iterations == 0 || iterations > static_cast<uint64_t>(k_int_max) ||
      password_length > static_cast<size_t>(k_int_max) ||
      salt.length() > static_cast<size_t>(k_int_max))
    return {};

  std::string output(32, '\0');
  if (1 != PKCS5_PBKDF2_HMAC(
               password, static_cast<int>(password_length),
               reinterpret_cast<const unsigned char *>(salt.data()),
               static_cast<int>(salt.length()), static_cast<int>(iterations),
               EVP_sha256(), static_cast<int>(output.length()),
               reinterpret_cast<unsigned char *>(output.data())))
    return {};

  return output;
}

std::string crypto_scram_stored_key(const char *password,
                                    size_t password_length,
                                    const std::string &salt,
                                    uint64_t iterations) {
  const auto salted_password =
      crypto_pbkdf2_sha256(password, password_length, salt, iterations);
  if (salted_password.empty()) return {};

  return crypto_sha256(crypto_hmac(salted_password, "Client Key"));
}

bool crypto_equal(const std::string &a, const std::string &b) {
  return a.length() == b.length() &&
         0 == CRYPTO_memcmp(a.data(), b.data(), a.length());
}

bool crypto_scram_proof_matches(const std::string &stored_key,
                                const std::string &auth_message,
                                const std::string &client_proof) {
  if (stored_key.empty()) return false;

  const auto client_signature = crypto_hmac(stored_key, auth_message);
  // a shorter proof would leave the ClientSignature's last bytes as they are
  // in the ClientKey, which matches when those bytes of the proof are zero
  if (client_signature.empty() ||
      client_proof.length() != client_signature.length())
    return false;

  const auto client_key = crypto_xor(client_signature, client_proof);
  return crypto_equal(crypto_sha256(client_key), stored_key);
}

}  // namespace authentication
}  // namespace mrs
