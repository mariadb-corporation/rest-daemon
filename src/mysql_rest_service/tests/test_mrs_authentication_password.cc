/*
  Copyright (c) 2026, MariaDB plc.

  This program is free software; you can redistribute it and/or modify
  it under the terms of the GNU General Public License, version 2.0,
  as published by the Free Software Foundation.

  This program is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with this program; if not, write to the Free Software
  Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301 USA
*/

#include <gtest/gtest.h>

#include <string>

#include "mrs/authentication/helper/crypto.h"
#include "mrs/authentication/helper/option_parser.h"
#include "mrs/authentication/helper/user_credentials.h"

using mrs::authentication::credentials_from_basic_authorization;
using mrs::authentication::credentials_from_json;
using mrs::authentication::crypto_equal;
using mrs::authentication::crypto_hmac;
using mrs::authentication::crypto_pbkdf2_sha256;
using mrs::authentication::crypto_scram_proof_matches;
using mrs::authentication::crypto_scram_stored_key;
using mrs::authentication::crypto_xor;
using mrs::authentication::UserOptionsParser;

namespace {

// the suite's MRS users (include/test/authentication_mrs.inc): password "test"
const std::string k_auth_string =
    "$A$005$VxmHRs/knOXHlsrB0onsYl8YmX0=$"
    "zBMKnT9FCep0IayH6aF5RI41z9EIGZoYalzD2MR971o=";

bool password_matches(const std::string &password) {
  auto ksi = UserOptionsParser(k_auth_string).decode();
  EXPECT_TRUE(ksi.is_valid);
  const auto stored_key = crypto_scram_stored_key(
      password.c_str(), password.length(), ksi.salt, ksi.iterations);
  return !stored_key.empty() && crypto_equal(stored_key, ksi.stored_key);
}

// A client's SCRAM-SHA-256 proof of `password` for `auth_message`:
// ClientKey XOR HMAC(StoredKey, AuthMessage)
struct Proof {
  std::string stored_key;
  std::string auth_message;
  std::string client_proof;
};

Proof scram_proof(const std::string &password,
                  const std::string &auth_message) {
  auto ksi = UserOptionsParser(k_auth_string).decode();
  EXPECT_TRUE(ksi.is_valid);
  const auto salted = crypto_pbkdf2_sha256(password.c_str(), password.length(),
                                           ksi.salt, ksi.iterations);
  const auto client_key = crypto_hmac(salted, "Client Key");
  return {ksi.stored_key, auth_message,
          crypto_xor(crypto_hmac(ksi.stored_key, auth_message), client_key)};
}

// A valid proof whose last byte is zero: such a proof without its last byte
// gave the right ClientKey
Proof scram_proof_ending_in_zero() {
  for (int i = 0; i < 100000; ++i) {
    auto proof = scram_proof("test", "n=user,r=nonce" + std::to_string(i));
    if (proof.client_proof.back() == '\0') return proof;
  }
  ADD_FAILURE() << "no proof ending in a zero byte";
  return {};
}

}  // namespace

TEST(MrsScramProof, the_password_s_proof_matches) {
  auto p = scram_proof("test", "n=user,r=abc");
  ASSERT_EQ(32u, p.client_proof.length());
  EXPECT_TRUE(
      crypto_scram_proof_matches(p.stored_key, p.auth_message, p.client_proof));
}

TEST(MrsScramProof, another_password_s_or_message_s_proof_does_not) {
  auto p = scram_proof("test", "n=user,r=abc");
  EXPECT_FALSE(crypto_scram_proof_matches(
      p.stored_key, p.auth_message,
      scram_proof("Test", p.auth_message).client_proof));
  EXPECT_FALSE(
      crypto_scram_proof_matches(p.stored_key, "n=user,r=abd", p.client_proof));
  EXPECT_FALSE(crypto_scram_proof_matches("", p.auth_message, p.client_proof));
}

TEST(MrsScramProof, a_proof_of_another_length_does_not) {
  auto p = scram_proof_ending_in_zero();
  ASSERT_FALSE(p.client_proof.empty());
  ASSERT_TRUE(
      crypto_scram_proof_matches(p.stored_key, p.auth_message, p.client_proof));

  // without its last (zero) byte, the proof gave the right ClientKey
  EXPECT_FALSE(crypto_scram_proof_matches(
      p.stored_key, p.auth_message,
      p.client_proof.substr(0, p.client_proof.length() - 1)));
  EXPECT_FALSE(crypto_scram_proof_matches(p.stored_key, p.auth_message,
                                          p.client_proof + '\0'));
  EXPECT_FALSE(crypto_scram_proof_matches(p.stored_key, p.auth_message, ""));
}

TEST(MrsPasswordLogin, stored_key_of_the_right_password_matches) {
  EXPECT_TRUE(password_matches("test"));
}

TEST(MrsPasswordLogin, stored_key_of_a_wrong_password_differs) {
  EXPECT_FALSE(password_matches("Test"));
  EXPECT_FALSE(password_matches(""));
  EXPECT_FALSE(password_matches("test "));
}

TEST(MrsPasswordLogin, no_stored_key_without_iterations) {
  EXPECT_TRUE(crypto_scram_stored_key("test", 4, "salt", 0).empty());
}

TEST(MrsPasswordLogin, crypto_equal) {
  EXPECT_TRUE(crypto_equal("abc", "abc"));
  EXPECT_FALSE(crypto_equal("abc", "abd"));
  EXPECT_FALSE(crypto_equal("abc", "ab"));
  EXPECT_TRUE(crypto_equal("", ""));
}

TEST(MrsPasswordLogin, basic_authorization) {
  // "user:pa:ss"
  auto c = credentials_from_basic_authorization("Basic dXNlcjpwYTpzcw==");
  ASSERT_TRUE(c.has_value());
  EXPECT_EQ("user", c->user);
  EXPECT_EQ(std::string("pa:ss"), std::string(c->password.c_str()));

  EXPECT_TRUE(credentials_from_basic_authorization("basic dXNlcjpwYTpzcw==")
                  .has_value());
  EXPECT_FALSE(credentials_from_basic_authorization("").has_value());
  EXPECT_FALSE(credentials_from_basic_authorization("Basic").has_value());
  EXPECT_FALSE(
      credentials_from_basic_authorization("Bearer abc.def.ghi").has_value());
  // "user", no colon
  EXPECT_FALSE(
      credentials_from_basic_authorization("Basic dXNlcg==").has_value());
  EXPECT_FALSE(credentials_from_basic_authorization("Basic !!!").has_value());
}

TEST(MrsPasswordLogin, json_credentials) {
  auto c = credentials_from_json(
      R"({"username": "u", "password": "p", "authApp": "a"})");
  ASSERT_TRUE(c.has_value());
  EXPECT_TRUE(c->has_password);
  EXPECT_EQ("u", c->credentials.user);
  EXPECT_EQ(std::string("p"), std::string(c->credentials.password.c_str()));

  // SCRAM's first message
  c = credentials_from_json(
      R"({"authApp": "a", "user": "u", "nonce": "n", "sessionType": "bearer"})");
  ASSERT_TRUE(c.has_value());
  EXPECT_FALSE(c->has_password);

  EXPECT_FALSE(credentials_from_json("not json").has_value());
}
