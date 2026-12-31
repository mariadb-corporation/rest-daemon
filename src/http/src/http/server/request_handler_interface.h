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

#ifndef ROUTER_SRC_HTTP_SRC_HTTP_SERVER_REQUEST_HANDLER_INTERFACE_H_
#define ROUTER_SRC_HTTP_SRC_HTTP_SERVER_REQUEST_HANDLER_INTERFACE_H_

#include <functional>

#include "http/base/request.h"

#include "mysqlrouter/http_server_lib_export.h"

namespace http {
namespace server {

class HTTP_SERVER_LIB_EXPORT RequestHandlerInterface {
 public:
  virtual ~RequestHandlerInterface() = default;

  virtual void route(http::base::Request &request) = 0;

  /**
   * restd: what is left of a request that route_or_defer() did not handle.
   */
  using Deferred = std::function<void(http::base::Request &)>;

  /**
   * restd: handle the request at once if that can't take long (a static
   * file, an error). The caller is a thread that does the I/O of many
   * connections.
   *
   * @returns what handles the request, for a thread that may wait; empty if
   *          the request is handled
   */
  virtual Deferred route_or_defer(http::base::Request &) {
    return [this](http::base::Request &request) { route(request); };
  }
};

}  // namespace server
}  // namespace http

#endif  // ROUTER_SRC_HTTP_SRC_HTTP_SERVER_REQUEST_HANDLER_INTERFACE_H_
