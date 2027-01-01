/*
  Copyright (c) 2022, 2026, Oracle and/or its affiliates.
  Copyright (c) 2026, 2027, MariaDB plc.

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

#ifndef ROUTER_SRC_REST_MRS_SRC_MRS_REST_HANDLER_REQUESTCONTEXT_H_
#define ROUTER_SRC_REST_MRS_SRC_MRS_REST_HANDLER_REQUESTCONTEXT_H_

#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include "collector/mysql_cache_manager.h"
#include "helper/http/url.h"
#include "http/base/request.h"
#include "mrs/database/entry/auth_user.h"
#include "mrs/http/cookie.h"
#include "mrs/http/header_accept.h"
#include "mrs/http/session_manager.h"
#include "mrs/interface/authorize_handler.h"
#include "mrs/interface/authorize_manager.h"
#include "mysql/harness/matcher_interface.h"

namespace mrs {

struct CacheEntry;

namespace rest {

struct RequestContext {
  using SqlSessionCached = ::collector::MysqlCacheManager::CachedObject;
  using AuthUser = ::mrs::database::entry::AuthUser;
  using Url = ::helper::http::Url;
  using HeaderAccept = ::mrs::http::HeaderAccept;
  using Request = ::http::base::Request;
  using Headers = ::http::base::Headers;
  using Session = ::mrs::http::SessionManager::Session;
  using Matcher = ::mysql_harness::MatcherInterface;

  RequestContext(interface::AuthorizeManager *auth_manager = nullptr)
      : auth_manager_{auth_manager} {}
  RequestContext(Request *r,
                 interface::AuthorizeManager *auth_manager = nullptr)
      : request{r},
        auth_manager_{auth_manager},
        accepts{get_in_headers().find_cstr("Accept")} {}

  Request *request{nullptr};
  std::shared_ptr<Session> session;
  // restd: the session's sign_in_mutex, held from the moment a sign-in request
  // has chosen its session until the request is answered. Declared after
  // `session`, so that it is released before the session can go.
  std::unique_lock<std::mutex> sign_in_lock;
  http::Cookie cookies{request};
  SqlSessionCached sql_session_cache;
  interface::AuthorizeManager *auth_manager_;
  std::shared_ptr<interface::AuthorizeHandler> selected_handler;

  HeaderAccept accepts;
  AuthUser user;
  // restd: the HTTP server's max_response_body_size, read once per request
  // (RestRequestHandler::handle_request); a larger response is answered 400
  uint64_t max_response_body_size{std::numeric_limits<uint64_t>::max()};
  // restd: the cached answer RestHandler::find_cached_get() found for this
  // request; handle_get() answers with it and doesn't look again
  std::shared_ptr<CacheEntry> cached_response;
  // restd: the GTID of what this request wrote, where its handler learned
  // it: the session's next reads wait for it (Session::note_write())
  std::string written_gtid;
  bool post_authentication{false};
  std::shared_ptr<Matcher> redirection_validator;

  Url get_http_url() { return Url{request->get_uri()}; }
  const Headers &get_in_headers() { return request->get_input_headers(); }
};

}  // namespace rest
}  // namespace mrs

#endif  // ROUTER_SRC_REST_MRS_SRC_MRS_REST_HANDLER_REQUESTCONTEXT_H_
