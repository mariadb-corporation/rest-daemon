/*
  Copyright (c) 2021, 2026, Oracle and/or its affiliates.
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

#ifndef ROUTER_SRC_REST_MRS_SRC_MRS_REST_ERROR_H_
#define ROUTER_SRC_REST_MRS_SRC_MRS_REST_ERROR_H_

#include <cstdint>
#include <string>

#include "http/base/request.h"
#include "http/base/status_code.h"

namespace mrs {
namespace http {

class Error {
 public:
  using Status = ::http::base::status_code::key_type;

 public:
  template <typename... T>
  Error(const Status s, const std::string &m, const T &...t) : status{s} {
    message = (m + ... + t);
  }

  Error(const Status s)
      : status{s}, message{HttpStatusCode::get_default_status_text(s)} {}
  Status status;
  std::string message;
};

/**
 * restd: refuses a response body larger than max_response_body_size.
 *
 * The HTTP server would drop it and answer 500; the request asked for more
 * than the server sends, so it gets 400 instead, before the whole body is
 * built where the caller can check early.
 */
inline void throw_if_response_too_large(uint64_t size, uint64_t max_size) {
  if (size > max_size)
    throw Error(HttpStatusCode::BadRequest,
                "The response would be larger than the server sends. Ask for "
                "fewer items, with the limit parameter.");
}

class ErrorChangeResponse {
 public:
  virtual ~ErrorChangeResponse() {}

  virtual const char *name() const = 0;
  virtual bool retry() const = 0;
  virtual Error change_response(::http::base::Request *request) const = 0;
};

class ErrorWithHttpHeaders : public ErrorChangeResponse {
 public:
  using Headers = std::vector<std::pair<std::string, std::string>>;

  ErrorWithHttpHeaders(HttpStatusCode::key_type status_code, Headers headers)
      : status_code_{status_code}, headers_{headers} {}

  const char *name() const override { return "ErrorWithHttpHeaders"; }
  bool retry() const override { return false; }
  Error change_response(::http::base::Request *request) const override {
    for (auto [k, v] : headers_) {
      request->get_output_headers().add(k.c_str(), v.c_str());
    }

    return Error(status_code_);
  }

 private:
  HttpStatusCode::key_type status_code_;
  Headers headers_;
};

class ErrorRedirect : public ErrorChangeResponse {
 public:
  ErrorRedirect(const std::string &redirect, const bool permanent = false)
      : redirect_{redirect}, permanent_{permanent} {}

  const char *name() const override { return "ErrorRedirect"; }
  bool retry() const override { return false; }
  Error change_response(::http::base::Request *request) const override {
    request->get_output_headers().add("Location", redirect_.c_str());
    return Error(permanent_ ? HttpStatusCode::PermanentRedirect
                            : HttpStatusCode::TemporaryRedirect);
  }

 private:
  std::string redirect_;
  bool permanent_;
};

}  // namespace http
}  // namespace mrs

#endif  // ROUTER_SRC_REST_MRS_SRC_MRS_REST_ERROR_H_
