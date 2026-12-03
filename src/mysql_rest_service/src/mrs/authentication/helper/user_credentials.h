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

#ifndef ROUTER_SRC_REST_MRS_SRC_MRS_AUTHENTICATION_HELPER_USER_CREDENTIALS_H_
#define ROUTER_SRC_REST_MRS_SRC_MRS_AUTHENTICATION_HELPER_USER_CREDENTIALS_H_

#include <optional>
#include <string>

#include "secure_string.h"  // NOLINT(build/include_subdir)

namespace mrs {
namespace authentication {

struct UserCredentials {
  std::string user;
  mysql_harness::SecureString password;
};

/**
 * The credentials of an `Authorization: Basic <base64(user:password)>`
 * header value; none when it isn't one.
 */
std::optional<UserCredentials> credentials_from_basic_authorization(
    const std::string &authorization);

struct JsonCredentials {
  UserCredentials credentials;
  bool has_password{false};
};

/**
 * The `username` and `password` of a JSON object; none when `body` isn't
 * JSON. `has_password` tells whether the object has a `password` member.
 */
std::optional<JsonCredentials> credentials_from_json(const std::string &body);

}  // namespace authentication
}  // namespace mrs

#endif  // ROUTER_SRC_REST_MRS_SRC_MRS_AUTHENTICATION_HELPER_USER_CREDENTIALS_H_
