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

// The bytes a client sends on an HTTP connection whose requests are handled
// on request threads, as the daemon does by default: HTTP/2 streams that are
// answered in another order than they came, HTTP/1.1 requests that wait for
// their handler, a connection that is stopped while requests are open, and
// answers that come after their stream or their connection is gone.
// http_request_fuzz covers the same bytes with the handlers called at once.
//
// The first three bytes of the input set the scene:
//   0  the size of the reads, as in http_request_fuzz (1..256 bytes)
//   1  bit 0: the handler that came last runs first; bits 1 to 3: a handler
//      runs every (1 + value) steps of the connection
//   2  the step after which the connection is stopped (0: never)
// A "request thread" is the fuzzer's own thread: the handlers a
// connection hands over are kept and run between the connection's steps,
// and what is left runs after the connection is gone.
//
// The handler answers "/big..." with 100 kB (more than an HTTP/2 client's
// first window takes), "/none..." not at all and "/throw..." with an
// exception; "/quick..." is answered where the request is read.
//
// Checked: no crash, no undefined behaviour, no exception in the
// connection's callbacks; a request reaches the handler with at most
// max_request_body_size body bytes.

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "fuzz_util.h"
#include "http/server/request_executor.h"
#include "server_connection_driver.h"

namespace {

constexpr uint64_t kMaxRequestBody = 4096;

class Handler : public http::server::RequestHandlerInterface {
 public:
  void route(http::base::Request &request) override {
    const auto path = request.get_uri().get_path();
    const auto &body = request.get_input_body();
    MRSD_FUZZ_CHECK(body.size() <= kMaxRequestBody,
                    "body bytes: " + std::to_string(body.size()));
    if (path.starts_with("/none")) return;
    if (path.starts_with("/throw")) throw std::runtime_error("handler");

    auto &out = request.get_output_buffer();
    if (path.starts_with("/big")) {
      out.get().assign(100000, 'b');
    } else {
      static const char kBody[] = "{\"items\":[]}";
      out.add(kBody, sizeof(kBody) - 1);
    }
    request.get_output_headers().add("Content-Type", "application/json");
    request.send_reply(200, "OK", out);
  }

  Deferred route_or_defer(http::base::Request &request) override {
    if (request.get_uri().get_path().starts_with("/quick")) {
      route(request);
      return {};
    }
    return RequestHandlerInterface::route_or_defer(request);
  }
};

// Keeps the handlers until the fuzzer runs them.
class HeldExecutor : public http::server::RequestExecutor {
 public:
  bool execute(Task task) override {
    tasks_.push_back(std::move(task));
    return true;
  }

  void run_one(const bool last_first) {
    if (tasks_.empty()) return;
    const auto it = last_first ? tasks_.end() - 1 : tasks_.begin();
    auto task = std::move(*it);
    tasks_.erase(it);
    task();
  }

  bool empty() const { return tasks_.empty(); }

 private:
  std::vector<Task> tasks_;
};

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size < 3) return 0;
  const size_t read_size = static_cast<size_t>(data[0]) + 1;
  const bool last_first = data[1] & 1;
  const size_t run_every = 1 + ((data[1] >> 1) & 7);
  const size_t stop_at = data[2];
  const std::string_view input(reinterpret_cast<const char *>(data + 3),
                               size - 3);

  Handler handler;
  HeldExecutor executor;
  http::test::ConnectionRunOptions options;
  options.executor = &executor;
  options.after_step = [&](http::test::FakeServerConnection &connection,
                           const size_t step) {
    if (step == stop_at) connection.stop();
    if (step % run_every == 0) executor.run_one(last_first);
  };

  std::error_code io_error;
  (void)http::test::run_server_connection(input, read_size, &handler,
                                          kMaxRequestBody, &io_error, options);
  // the connection is gone: these answers have nowhere to go
  while (!executor.empty()) executor.run_one(last_first);

  MRSD_FUZZ_CHECK(
      !http::test::is_callback_exception(io_error),
      std::string("exception in a libcno callback: ") + cno_error()->text);
  return 0;
}
