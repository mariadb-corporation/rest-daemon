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

#include "http/server/request_thread_pool.h"

#include <string>
#include <utility>

#include "my_thread.h"  // NOLINT(build/include_subdir)

namespace http {
namespace server {

RequestThreadPool::RequestThreadPool(size_t threads) {
  threads_.reserve(threads);
  for (size_t index = 0; index < threads; ++index) {
    threads_.emplace_back([this, index]() { run(index); });
  }
}

RequestThreadPool::~RequestThreadPool() { stop(); }

bool RequestThreadPool::execute(Task task) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) return false;
    tasks_.push_back(std::move(task));
  }
  has_work_.notify_one();
  return true;
}

void RequestThreadPool::stop() {
  std::deque<Task> dropped;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stopping_ = true;
    dropped.swap(tasks_);
  }
  has_work_.notify_all();
  for (auto &thread : threads_) {
    if (thread.joinable()) thread.join();
  }
  // `dropped` goes here, with what its tasks hold, outside of the lock.
}

void RequestThreadPool::run(size_t index) {
  my_thread_self_setname(("HttpReq-" + std::to_string(index)).c_str());

  for (;;) {
    Task task;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      has_work_.wait(lock, [this]() { return stopping_ || !tasks_.empty(); });
      if (stopping_) return;
      task = std::move(tasks_.front());
      tasks_.pop_front();
    }
    task();
  }
}

}  // namespace server
}  // namespace http
