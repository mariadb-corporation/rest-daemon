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

// Runs the HTTP server's connection class (http::server::ServerConnection) on
// a fake socket: what a client sent goes in, what the server wrote back comes
// out, with no network and no io_context. For the unit tests
// (test_server_connection.cc) and the fuzzer fuzz/http_request_fuzz.cc.

#ifndef ROUTER_SRC_HTTP_TESTS_SERVER_CONNECTION_DRIVER_H_
#define ROUTER_SRC_HTTP_TESTS_SERVER_CONNECTION_DRIVER_H_

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "http/server/request_executor.h"
#include "http/base/request.h"
#include "http/cno/error_code.h"
#include "http/server/connection.h"
#include "http/server/request_handler_interface.h"
#include "mysql/harness/net_ts/internet.h"
#include "mysql/harness/net_ts/io_context.h"

namespace http {
namespace test {

// The state the fake socket works on: what the client sent and has not been
// read yet, what the server wrote, and the completions of the socket's
// operations, which run() executes one after the other (a real socket runs
// them from the io_context; running them from inside async_receive() would
// recurse once per read).
struct FakeIo {
  std::string_view input;
  size_t read_size;
  std::string output;
  std::deque<std::function<void()>> completions;
  // The client keeps the connection open after its last byte: the read that
  // would get the end of the input waits in `waiting_read` until a cancel,
  // or until run_server_connection() has nothing else to do.
  bool client_waits{false};
  std::function<void()> waiting_read;
};

class FakeSocket {
 public:
  explicit FakeSocket(FakeIo *io) : io_{io} {}

  template <typename Option>
  stdx::expected<void, std::error_code> set_option(const Option &) {
    return {};
  }
  void set_parent(const char *) {}

  // http::base::Connection asks the TCP socket below: is_open() lets it
  // write its output, remote_endpoint() fails (not connected).
  net::ip::tcp::socket &lower_layer() { return lower_socket(); }
  const net::ip::tcp::socket &lower_layer() const { return lower_socket(); }

  stdx::expected<void, std::error_code> close() { return {}; }
  stdx::expected<void, std::error_code> shutdown(
      net::socket_base::shutdown_type) {
    return {};
  }
  // a read that waits for the client ends (as with the end of the input:
  // the connection that cancels is stopped and doesn't look at the error)
  stdx::expected<void, std::error_code> cancel() {
    if (io_->waiting_read) {
      io_->completions.push_back(std::exchange(io_->waiting_read, nullptr));
    }
    return {};
  }

  // the connection's way to its "I/O thread": what a request handler on
  // another thread leaves for it
  template <typename F>
  void post(F &&f) {
    io_->completions.emplace_back(std::forward<F>(f));
  }

  template <typename Buffers, typename Handler>
  void async_send(const Buffers &buffers, Handler &&handler) {
    size_t size = 0;
    for (const auto &b : buffers) {
      const net::const_buffer cb = b;
      io_->output.append(static_cast<const char *>(cb.data()), cb.size());
      size += cb.size();
    }
    io_->completions.emplace_back(
        [h = std::forward<Handler>(handler), size]() mutable {
          h(std::error_code{}, size);
        });
  }

  template <typename Handler>
  void async_receive(const net::mutable_buffer &buffer, Handler &&handler) {
    io_->completions.emplace_back(
        [io = io_, h = std::forward<Handler>(handler), buffer]() mutable {
          if (io->input.empty()) {
            auto end = [h]() mutable {
              h(make_error_code(net::stream_errc::eof), size_t{0});
            };
            if (io->client_waits) {
              io->waiting_read = std::move(end);
            } else {
              end();
            }
            return;
          }
          const size_t n =
              std::min({io->read_size, buffer.size(), io->input.size()});
          std::memcpy(buffer.data(), io->input.data(), n);
          io->input.remove_prefix(n);
          h(std::error_code{}, n);
        });
  }

 private:
  static net::ip::tcp::socket &lower_socket() {
    static net::io_context io_ctx;
    static net::ip::tcp::socket socket = [] {
      net::ip::tcp::socket s(io_ctx);
      (void)s.open(net::ip::tcp::v4());
      return s;
    }();
    return socket;
  }

  FakeIo *io_;
};

using FakeServerConnection = http::server::ServerConnection<FakeSocket>;

class FakeConnectionCallbacks
    : public FakeServerConnection::ConnectionStatusCallbacks {
 public:
  explicit FakeConnectionCallbacks(
      uint64_t max_request_body_size,
      http::server::RequestExecutor *executor = nullptr)
      : max_request_body_size_{max_request_body_size}, executor_{executor} {}

  void on_connection_close(FakeServerConnection::Parent *) override {
    closed = true;
  }
  void on_connection_io_error(FakeServerConnection::Parent *,
                              const std::error_code &ec) override {
    io_error = ec;
  }
  uint64_t max_request_body_size() const override {
    return max_request_body_size_;
  }
  uint64_t max_response_body_size() const override { return 1 << 20; }
  void log_max_request_body_size_rejection(uint64_t,
                                           std::optional<uint64_t>) override {}
  void log_max_response_body_size_rejection(uint64_t, uint64_t) override {}
  http::server::RequestExecutor *request_executor() override {
    return executor_;
  }

  std::error_code io_error;
  // the server deletes a connection that closed
  bool closed{false};

 private:
  uint64_t max_request_body_size_;
  // where the request handlers run; nullptr: in the connection's callbacks
  http::server::RequestExecutor *executor_;
};

/**
 * Whether `ec`, as the connection reports it to on_connection_io_error(), is
 * an exception that a libcno callback caught (cno/callback_init.cc turns it
 * into a libcno assertion error and the connection closes without a reply).
 */
inline bool is_callback_exception(const std::error_code &ec) {
  cno_error_t assertion{};
  assertion.code = CNO_ERRNO_ASSERTION;
  return ec && ec == make_error_code(&assertion);
}

/**
 * A "request thread" that is the caller's own: keeps the handlers a
 * connection hands over until run_one().
 */
class HeldExecutor : public http::server::RequestExecutor {
 public:
  bool execute(Task task) override {
    tasks.push_back(std::move(task));
    return true;
  }

  // Runs the handler held longest, or the newest. False: none is held.
  bool run_one(const bool last_first = false) {
    if (tasks.empty()) return false;
    auto task = std::move(last_first ? tasks.back() : tasks.front());
    if (last_first) {
      tasks.pop_back();
    } else {
      tasks.pop_front();
    }
    task();
    return true;
  }

  std::deque<Task> tasks;
};

/**
 * What run_server_connection() does beside feeding the input.
 */
struct ConnectionRunOptions {
  // gets the request handlers in place of the connection's callbacks
  http::server::RequestExecutor *executor{nullptr};
  // called after each completion, with the number of steps so far: the
  // place to run what the executor holds, or to stop the connection
  std::function<void(FakeServerConnection &, size_t)> after_step;
  // called when the connection waits for nothing but its client, which
  // keeps the connection open after its input as long as this is set and
  // returns true: there may be something again (a held handler ran). False:
  // the client closes, or the run ends if the connection doesn't read
  std::function<bool()> when_idle;
};

/**
 * Feeds `input` to a server connection in reads of `read_size` bytes and
 * returns what the server wrote back. Every method the server knows is
 * allowed. The connection's last I/O error goes to `io_error`, if given: an
 * exception in its callbacks closes the connection with an error that
 * is_callback_exception() tells.
 */
inline std::string run_server_connection(
    std::string_view input, size_t read_size,
    http::server::RequestHandlerInterface *handler,
    uint64_t max_request_body_size, std::error_code *io_error = nullptr,
    const ConnectionRunOptions &options = {}) {
  FakeIo io;
  io.input = input;
  io.read_size = std::max<size_t>(read_size, 1);
  io.client_waits = static_cast<bool>(options.when_idle);

  http::base::method::Bitset allowed_methods;
  allowed_methods.set();
  FakeConnectionCallbacks callbacks(max_request_body_size, options.executor);
  {
    FakeServerConnection connection(FakeSocket{&io}, &allowed_methods, handler,
                                    &callbacks);
    connection.start();
    // at most one read per input byte, plus the sends and the end
    const size_t max_steps = 4 * input.size() + 64;
    for (size_t step = 1; step <= max_steps; ++step) {
      if (io.completions.empty()) {
        if (options.when_idle && options.when_idle()) continue;
        if (!io.waiting_read) break;
        io.completions.push_back(std::exchange(io.waiting_read, nullptr));
        continue;
      }
      auto completion = std::move(io.completions.front());
      io.completions.pop_front();
      completion();
      // the server has deleted the connection by now
      if (callbacks.closed) break;
      if (options.after_step) options.after_step(connection, step);
    }
    // the completions left refer to the connection: drop them first
    io.completions.clear();
    io.waiting_read = nullptr;
  }
  if (io_error) *io_error = callbacks.io_error;
  return io.output;
}

}  // namespace test
}  // namespace http

#endif  // ROUTER_SRC_HTTP_TESTS_SERVER_CONNECTION_DRIVER_H_
