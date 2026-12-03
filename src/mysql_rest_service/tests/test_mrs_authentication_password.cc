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
using mrs::authentication::crypto_scram_stored_key;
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

}  // namespace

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
