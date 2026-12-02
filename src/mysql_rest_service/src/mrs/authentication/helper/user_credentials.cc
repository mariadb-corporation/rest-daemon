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

#include "mrs/authentication/helper/user_credentials.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

#include "helper/json/rapid_json_to_struct.h"
#include "helper/json/text_to.h"
#include "mysql/harness/string_utils.h"
#include "mysqlrouter/base64.h"

namespace mrs {
namespace authentication {

namespace {

class CredentialOptions
    : public helper::json::RapidReaderHandlerStringValuesToStruct<
          JsonCredentials> {
 public:
  void handle_object_value(const std::string &key,
                           std::string &&value) override {
    if (key == "username") {
      result_.credentials.user = std::move(value);
    } else if (key == "password") {
      result_.credentials.password = std::move(value);
      result_.has_password = true;
    }
  }
};

}  // namespace

std::optional<UserCredentials> credentials_from_basic_authorization(
    const std::string &authorization) {
  const auto args = mysql_harness::split_string(authorization, ' ', false);
  if (args.size() < 2 || mysql_harness::make_lower(args[0]) != "basic" ||
      args[1].empty())
    return {};

  std::vector<uint8_t> decoded;
  try {
    decoded = Base64::decode(args[1].c_str());
  } catch (const std::runtime_error &) {
    return {};
  }

  auto it = std::find(decoded.begin(), decoded.end(), ':');
  if (it == decoded.end()) return {};

  return UserCredentials{std::string(decoded.begin(), it),
                         mysql_harness::SecureString(it + 1, decoded.end())};
}

std::optional<JsonCredentials> credentials_from_json(const std::string &body) {
  auto result = helper::json::text_to_handler<CredentialOptions>(body);
  if (!result) return {};
  return std::move(*result);
}

}  // namespace authentication
}  // namespace mrs
