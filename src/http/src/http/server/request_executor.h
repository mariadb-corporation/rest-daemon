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

#ifndef ROUTER_SRC_HTTP_SRC_HTTP_SERVER_REQUEST_EXECUTOR_H_
#define ROUTER_SRC_HTTP_SRC_HTTP_SERVER_REQUEST_EXECUTOR_H_

#include <functional>

#include "mysqlrouter/http_server_lib_export.h"

namespace http {
namespace server {

/**
 * Runs the request handlers away from the threads that do the connections'
 * I/O, so that a request that takes long holds up neither the other requests
 * of its connection (HTTP/2 streams) nor the other connections of its I/O
 * thread.
 */
class HTTP_SERVER_LIB_EXPORT RequestExecutor {
 public:
  using Task = std::function<void()>;

  virtual ~RequestExecutor() = default;

  /**
   * Run `task` some time later on another thread.
   *
   * @retval false the task isn't taken: the executor is stopping
   */
  [[nodiscard]] virtual bool execute(Task task) = 0;
};

}  // namespace server
}  // namespace http

#endif  // ROUTER_SRC_HTTP_SRC_HTTP_SERVER_REQUEST_EXECUTOR_H_
