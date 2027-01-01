/*
  Copyright (c) 2021, 2026, Oracle and/or its affiliates.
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

#ifndef ROUTER_SRC_MYSQL_REST_SERVICE_INCLUDE_MRS_INTERFACE_REST_HANDLER_H_
#define ROUTER_SRC_MYSQL_REST_SERVICE_INCLUDE_MRS_INTERFACE_REST_HANDLER_H_

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "mrs/interface/http_result.h"
#include "mrs/interface/universal_id.h"

class HttpRequest;

namespace mysqlrouter {
class MySQLSession;
}  // namespace mysqlrouter

namespace mrs {

namespace http {
class Error;
}  // namespace http

namespace rest {
struct RequestContext;
}  // namespace rest

namespace interface {

class AuthorizeManager;

using Parameters = std::map<std::string, std::string>;

class ReqRes {
 public:
  bool header_{false};
  bool body_{false};
};

class Request : public ReqRes {
 public:
};

class Response : public ReqRes {
 public:
  bool detailed_errors_{false};
};

class Options {
 public:
  Options() {}

  Parameters parameters_;

  class AllowedOrigins {
   public:
    enum AllowedOriginsType { AllowNone, AllowAll, AllowSpecified };

    AllowedOriginsType type{AllowNone};
    std::vector<std::string> allowed_origins;
  } allowed_origins;

  class Debug {
   public:
    Debug() {}

    class Http {
     public:
      Http() {}
      Request request;
      Response response;
    } http;
    bool log_exceptions{false};
  } debug;

  class Metadata {
   public:
    Metadata() {}

    bool gtid{true};
  } metadata;

  class Query {
   public:
    uint64_t wait{1};
    uint64_t timeout{0};

    // query db with MySQL Internal auth user
    bool passthrough_db_user{false};
  } query;

  class Result {
   public:
    // restd: off unless an option asks for them (MRS: on)
    bool include_links{false};
    uint64_t cache_ttl_ms{0};
  } result;
};

class RestHandler : public std::enable_shared_from_this<RestHandler> {
 public:
  using SqlSession = mysqlrouter::MySQLSession;
  using RequestContext = mrs::rest::RequestContext;
  using Parameters = mrs::interface::Parameters;
  using HttpResult = mrs::interface::HttpResult;

  enum class Authorization { kNotNeeded, kRequires, kCheck };

  class Configuration {
   public:
    virtual ~Configuration() = default;

    virtual bool may_log_request() const { return false; }
  };

 public:
  virtual ~RestHandler() = default;

  virtual void initialize(const Configuration &configuration) = 0;
  virtual bool may_check_access() const = 0;
  /// Whether what a request writes is one transaction: all of it or
  /// nothing. Only then may a request that a server refused (read-only) run
  /// a second time on another server. Not so for a procedure, a function or
  /// a script, whose statements may each commit by themselves.
  virtual bool writes_in_one_transaction() const { return false; }
  // restd: its POST, PUT and DELETE change the application's data, so a
  // session's reads afterwards skip the response cache
  // (Session::note_write()). Not so a sign-in or a sign-out.
  virtual bool writes_data() const { return false; }
  virtual Authorization requires_authentication() const = 0;

  virtual const std::string &get_url_host() const = 0;
  virtual const std::string &get_protocol() const = 0;
  virtual const std::string &get_service_path() const = 0;
  virtual const std::string &get_schema_path() const = 0;
  virtual const std::string &get_db_object_path() const = 0;
  virtual UniversalId get_service_id() const = 0;
  virtual UniversalId get_db_object_id() const = 0;
  virtual UniversalId get_schema_id() const = 0;
  virtual uint32_t get_access_rights() const = 0;
  virtual const Options &get_options() const = 0;

  virtual void authorization(RequestContext *ctxt) = 0;
  virtual bool request_begin(RequestContext *ctxt) = 0;
  virtual void request_end(RequestContext *ctxt) = 0;
  virtual bool request_error(RequestContext *ctxt, const http::Error &e) = 0;
  /// restd: whether a GET can be answered from the response cache right
  /// now. Then `ctxt->cached_response` is set and handle_get() answers with
  /// it, without a database connection and without waiting: the request is
  /// handled on the I/O thread. Nothing of the request is changed, and no
  /// exception leaves: what would throw is for handle_get() to report.
  virtual bool find_cached_get(RequestContext *) { return false; }
  virtual HttpResult handle_get(RequestContext *ctxt) = 0;
  virtual HttpResult handle_post(RequestContext *ctxt,
                                 const std::vector<uint8_t> &document) = 0;
  virtual HttpResult handle_delete(RequestContext *ctxt) = 0;
  virtual HttpResult handle_put(RequestContext *ctxt) = 0;
};

}  // namespace interface
}  // namespace mrs

#endif  // ROUTER_SRC_MYSQL_REST_SERVICE_INCLUDE_MRS_INTERFACE_REST_HANDLER_H_
