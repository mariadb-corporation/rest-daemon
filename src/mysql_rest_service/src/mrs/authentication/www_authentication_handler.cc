/*
  Copyright (c) 2022, 2026, Oracle and/or its affiliates.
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

#include "mrs/authentication/www_authentication_handler.h"

#include <utility>

#include "helper/container/map.h"
#include "helper/json/error.h"
#include "mrs/authentication/helper/user_credentials.h"
#include "mrs/http/error.h"
#include "mrs/rest/request_context.h"


#include "mysql/harness/logging/logging.h"
IMPORT_LOG_FUNCTIONS()

namespace mrs {
namespace authentication {

const static char *kBasicSchema = "basic";

using AuthApp = mrs::database::entry::AuthApp;
using AuthUser = mrs::database::entry::AuthUser;
using Session = mrs::http::SessionManager::Session;

bool WwwAuthenticationHandler::redirects(RequestContext &ctxt) const {
  log_debug("WwwAuthenticationHandler::redirects %s",
            (!ctxt.post_authentication ? "yes" : "no"));
  return !ctxt.post_authentication;
}

bool WwwAuthenticationHandler::authorize(RequestContext &ctxt,
                                         const SessionPtr &session,
                                         AuthUser *out_user) {
  log_debug("WwwAuth: Authorize user");
  if (session->state == Session::kUserVerified) {
    log_debug("WwwAuth: user already verified");
    *out_user = session->user;
    return true;
  }

  auto method = ctxt.request->get_method();
  Credentials credentials_opt;

  if (HttpMethod::Get == method)
    credentials_opt = authorize_method_get(ctxt, session.get());
  else if (HttpMethod::Post == method)
    credentials_opt = authorize_method_post(ctxt, session.get());

  if (verify_credential(credentials_opt, &ctxt.sql_session_cache, out_user)) {
    {
      std::lock_guard<std::mutex> lck{session->user_mutex};
      session->user = *out_user;
    }
    session->state = Session::kUserVerified;

    init_session(session, credentials_opt);
    return true;
  }

  return false;
}

std::optional<std::string>
WwwAuthenticationHandler::get_session_id_from_request_data(RequestContext &) {
  return {};
}

static std::string find_header_or(const ::http::base::Headers &headers,
                                  const std::string &name,
                                  std::string &&default_value) {
  auto result = headers.find(name);
  if (!result) return std::move(default_value);

  return *result;
}

bool WwwAuthenticationHandler::validate_redirection_url(
    const std::optional<std::string> &redirect) {
  if (!redirect.has_value()) return true;

  const auto &v = redirect.value();
  try {
    // 1. Relative protocol check
    if (v.length() > 2 && v[0] == '/' && v[1] == '/') return false;

    // 2. Forbids %0A %0B %00 %20 etc various others
    auto u = mysqlrouter::URIParser::parse(
        redirect.value(), /*allow_path_rootless*/ true,
        /*allow_schemeless*/ true, /*path_keep_last_slash*/ true,
        /*query_single_parameter_when_cant_parse*/ true,
        /*keep_empty_root*/ true);

    // 3. Lets be strict forbid URL with credentials
    if (!u.username.empty() || !u.password.empty()) return false;

    // 4. Only know protocols, this check is complementary to 1.
    if (!u.scheme.empty()) {
      if (u.scheme != "http" && u.scheme != "https") return false;
    }

    // 5. double slashes in path & path traversing
    const auto k_count = u.path.size();
    for (size_t i = 0; i < k_count; ++i) {
      const auto &p = u.path[i];
      // Double slash is not allowed
      if (p.empty() && i != k_count - 1) return false;
      if (p == ".." || p == ".") return false;
    }

  } catch (const std::exception &) {
    return false;
  }

  return true;
}

WwwAuthenticationHandler::Credentials
WwwAuthenticationHandler::authorize_method_get(RequestContext &ctxt,
                                               Session *session) {
  auto url = ctxt.get_http_url();

  url.get_if_query_parameter("onCompletionRedirect",
                             &session->users_on_complete_url_redirection);
  url.get_if_query_parameter("onCompletionClose",
                             &session->users_on_complete_timeout);

  if (!validate_redirection_url(session->users_on_complete_url_redirection)) {
    log_debug("URL redirection is invalid.");
    // Ignore the error, but the redirection URL is not usable, lets fail the
    // authentication.
    session->users_on_complete_url_redirection.reset();

    throw http::Error{HttpStatusCode::Unauthorized};
  }

  if (ctxt.redirection_validator &&
      session->users_on_complete_url_redirection.has_value()) {
    if (!ctxt.redirection_validator->is_valid()) {
      log_debug("URL validation pattern is invalid.");
      session->users_on_complete_url_redirection.reset();
      throw http::Error{HttpStatusCode::Unauthorized};
    }

    if (!ctxt.redirection_validator->matches(
            session->users_on_complete_url_redirection.value())) {
      log_debug("URL validation pattern doesn't match '%s'.",
                session->users_on_complete_url_redirection.value().c_str());
      session->users_on_complete_url_redirection.reset();
      throw http::Error{HttpStatusCode::Unauthorized};
    }
  }

  if (session->users_on_complete_url_redirection.has_value()) {
  }

  auto authorization =
      find_header_or(ctxt.get_in_headers(), kAuthorization, "");
  auto credentials = credentials_from_basic_authorization(authorization);
  if (!credentials) {
    log_debug("WwwAuth: no valid Basic authorization, retry.");
    throw_add_www_authenticate(kBasicSchema);
  }

  return std::move(*credentials);
}

WwwAuthenticationHandler::Credentials
WwwAuthenticationHandler::authorize_method_post(RequestContext &ctxt,
                                                Session *) {
  auto user_post_data = credentials_from_json(ctxt.request->get_input_body());

  if (!user_post_data) throw helper::json::ErrorJsonParse();

  ctxt.post_authentication = true;

  return std::move(user_post_data->credentials);
}

const AuthApp &WwwAuthenticationHandler::get_entry() const { return entry_; }

void WwwAuthenticationHandler::throw_add_www_authenticate(const char *schema) {
  class ErrorAddWwwBasicAuth : public http::ErrorChangeResponse {
   public:
    ErrorAddWwwBasicAuth(const std::string &schema) : schema_{schema} {}

    const char *name() const override { return "ErrorAddWwwBasicAuth"; }
    bool retry() const override { return true; }
    http::Error change_response(::http::base::Request *request) const override {
      request->get_output_headers().add(kWwwAuthenticate, schema_.c_str());

      return http::Error{HttpStatusCode::Unauthorized};
    }

   private:
    const std::string schema_;
  };

  throw ErrorAddWwwBasicAuth(schema);
}

}  // namespace authentication
}  // namespace mrs
