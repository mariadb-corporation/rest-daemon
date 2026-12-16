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
  Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
*/

// What an unauthenticated client sends to log in or to prove a login:
//
// - a bearer token (helper::Jwt::parse, create, verify, as
//   AuthorizeManager reads and checks the Authorization header);
// - the two SCRAM messages, as JSON and as the SASL form
//   (create_scram_parser: set_initial_request, set_challange, set_continue);
// - the credentials of a one-step login, `Authorization: Basic` and the
//   JSON body (credentials_from_basic_authorization, credentials_from_json);
// - the options of a REST user (UserOptionsParser).
//
// The first byte picks the parser, the rest is its input (for SCRAM: the two
// messages, split at the first NUL).
//
// Checked: no crash, no undefined behaviour; a rejected input is a
// std::exception or an mrs::interface::HttpResult (a forced reply, which
// RestRequestHandler catches: a failed login for the client); no token verifies with a
// secret that no input was signed with (HS256, the one algorithm the daemon
// takes).

#include <cstddef>
#include <cstdint>
#include <exception>
#include <string>

#include "fuzz_util.h"
#include "helper/token/jwt.h"
#include "mrs/authentication/helper/option_parser.h"
#include "mrs/authentication/helper/scram.h"
#include "mrs/authentication/helper/user_credentials.h"
#include "mrs/interface/http_result.h"

namespace {

// No corpus input is signed with it.
const std::string kSecret = "restd-fuzz-secret-in-no-corpus-input";

void fuzz_jwt(const std::string &token) {
  helper::JwtHolder holder;
  try {
    helper::Jwt::parse(token, &holder);
    const auto jwt = helper::Jwt::create(holder);
    if (!jwt.is_valid()) return;
    (void)jwt.get_header_claim_algorithm();
    (void)jwt.get_header_claim_type();
    for (const auto &name : jwt.get_payload_claim_names()) {
      (void)jwt.get_payload_claim_custom(name);
    }
    // AuthorizeManager::authorize_jwt() takes only HS256 tokens, and checks
    // that before verify(), which also accepts an unsigned "none" token.
    if (jwt.get_header_claim_algorithm() == "HS256") {
      MRSD_FUZZ_CHECK(!jwt.verify(kSecret), "token: " + token);
    }
  } catch (const std::exception &) {
  } catch (const mrs::interface::HttpResult &) {
    // a forced reply, which RestRequestHandler catches
  }
}

void fuzz_scram(bool is_json, const std::string &input) {
  const auto nul = input.find('\0');
  const auto first = input.substr(0, nul);
  const auto second = nul == std::string::npos ? "" : input.substr(nul + 1);

  auto parser = mrs::authentication::create_scram_parser(is_json);
  try {
    const auto initial = parser->set_initial_request(first);
    mrs::authentication::ScramServerAuthChallange challenge;
    challenge.salt = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    challenge.iterations = 4096;
    challenge.nonce_ex = initial.nonce + "server-nonce";
    (void)parser->set_challange(challenge, "session-id");
    (void)parser->set_continue(second);
    (void)parser->get_auth_message();
  } catch (const std::exception &) {
  } catch (const mrs::interface::HttpResult &) {
    // a forced reply, which RestRequestHandler catches
  }
}

void fuzz_credentials(const std::string &input) {
  try {
    (void)mrs::authentication::credentials_from_basic_authorization(input);
    (void)mrs::authentication::credentials_from_basic_authorization("Basic " +
                                                                    input);
    (void)mrs::authentication::credentials_from_json(input);
  } catch (const std::exception &) {
  } catch (const mrs::interface::HttpResult &) {
    // a forced reply, which RestRequestHandler catches
  }
}

void fuzz_user_options(const std::string &input) {
  try {
    mrs::authentication::UserOptionsParser parser(input);
    if (parser.is_valid()) (void)parser.decode();
  } catch (const std::exception &) {
  } catch (const mrs::interface::HttpResult &) {
    // a forced reply, which RestRequestHandler catches
  }
}

}  // namespace

extern "C" int LLVMFuzzerInitialize(int *, char ***) {
  mrsd::fuzz::init_quiet_logging();
  return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size < 1) return 0;
  const uint8_t which = data[0];
  const std::string input(reinterpret_cast<const char *>(data + 1), size - 1);

  switch (which % 5) {
    case 0:
      fuzz_jwt(input);
      break;
    case 1:
      fuzz_scram(true, input);
      break;
    case 2:
      fuzz_scram(false, input);
      break;
    case 3:
      fuzz_credentials(input);
      break;
    case 4:
      fuzz_user_options(input);
      break;
  }
  return 0;
}
