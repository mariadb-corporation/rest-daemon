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

#ifndef ROUTER_SRC_HTTP_SRC_HTTP_SERVER_REQUEST_THREAD_POOL_H_
#define ROUTER_SRC_HTTP_SRC_HTTP_SERVER_REQUEST_THREAD_POOL_H_

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#include "http/server/request_executor.h"
#include "mysqlrouter/http_server_lib_export.h"

namespace http {
namespace server {

/**
 * A fixed number of threads that run the request handlers.
 */
class HTTP_SERVER_LIB_EXPORT RequestThreadPool : public RequestExecutor {
 public:
  explicit RequestThreadPool(size_t threads);
  ~RequestThreadPool() override;

  RequestThreadPool(const RequestThreadPool &) = delete;
  RequestThreadPool &operator=(const RequestThreadPool &) = delete;

  [[nodiscard]] bool execute(Task task) override;

  /**
   * Let the tasks that run finish, drop the ones that wait, and end the
   * threads.
   */
  void stop();

  size_t size() const { return threads_.size(); }

 private:
  void run(size_t index);

  std::mutex mutex_;
  std::condition_variable has_work_;
  std::deque<Task> tasks_;
  bool stopping_{false};
  std::vector<std::thread> threads_;
};

}  // namespace server
}  // namespace http

#endif  // ROUTER_SRC_HTTP_SRC_HTTP_SERVER_REQUEST_THREAD_POOL_H_
