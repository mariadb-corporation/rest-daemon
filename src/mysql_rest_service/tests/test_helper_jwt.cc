/*  Copyright (c) 2022, 2026, Oracle and/or its affiliates.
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

#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <map>

#include "helper/token/jwt.h"
#include "helper/token/jwt_holder.h"

TEST(Jwt, verify_with_valid_signature) {
  helper::JwtHolder holder;
  //  {
  //    "alg": "HS256",
  //    "typ": "JWT"
  //  }
  helper::Jwt::parse(
      "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9."
      "eyJzdWIiOiIxMjM0NTY3ODkwIiwibmFtZSI6IkpvaG4gRG9lIiwiaWF0IjoxNTE2MjM5MDIy"
      "fQ.XbPfbIHMI6arZ3Y922BhjWgQzWXcXNrz0ogtVhfEd2o",
      &holder);
  auto jwt = helper::Jwt::create(holder);
  ASSERT_TRUE(jwt.is_valid());
  ASSERT_TRUE(jwt.verify("secret"));
}

TEST(Jwt, verify_with_tempered_payload) {
  helper::JwtHolder holder;
  helper::Jwt::parse(
      "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9."
      "e30"
      ".XbPfbIHMI6arZ3Y922BhjWgQzWXcXNrz0ogtVhfEd2o",
      &holder);
  auto jwt = helper::Jwt::create(holder);
  ASSERT_TRUE(jwt.is_valid());
  ASSERT_FALSE(jwt.verify("secret"));
}

TEST(Jwt, verivy_payload_marked_none) {
  helper::JwtHolder holder;
  //  {
  //    "alg": "none",
  //    "typ": "JWT"
  //  }
  helper::Jwt::parse("eyJhbGciOiJub25lIiwidHlwIjoiSldUIn0.e30", &holder);
  auto jwt = helper::Jwt::create(holder);
  ASSERT_TRUE(jwt.is_valid());

  // The payload is valid, because alg is set to none.
  ASSERT_TRUE(jwt.verify("secret"));
}

// restd: a header or payload that is JSON but not an object is refused;
// reading its claims crashed the daemon (found by fuzz/auth_fuzz)
TEST(Jwt, header_not_an_object_is_refused) {
  for (const char *token : {"MjI0.e30",            // header: 224
                            "WzEsMl0.e30",         // header: [1,2]
                            "InN0ciI.e30",         // header: "str"
                            "bnVsbA.e30"}) {       // header: null
    SCOPED_TRACE(token);
    helper::JwtHolder holder;
    helper::Jwt::parse(token, &holder);
    ASSERT_THROW(helper::Jwt::create(holder), std::exception);
  }
}

TEST(Jwt, payload_not_an_object_is_refused) {
  helper::JwtHolder holder;
  //  {"alg":"HS256","typ":"JWT"} . [1]
  helper::Jwt::parse("eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9.WzFd.AAAA", &holder);
  ASSERT_THROW(helper::Jwt::create(holder), std::exception);
}

TEST(Jwt, generate_token) {
  rapidjson::Document payload;
  payload.SetObject();
  auto jwt = helper::Jwt::create("none", payload);
  ASSERT_EQ(std::string("eyJ0eXAiOiJKV1QiLCJhbGciOiJub25lIn0.e30"),
            jwt.sign("secret"));
}
