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

// restd: HTTP/2 streams and request handlers that run away from the I/O
// thread, on a server connection with a socket and an executor the test
// steps by hand. The client side of HTTP/2 is libcno's.

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "cno/core.h"
#include "http/base/request.h"
#include "http/server/connection.h"
#include "http/server/request_executor.h"
#include "http/server/request_handler_interface.h"
#include "http/server/request_thread_pool.h"
#include "mysql/harness/net_ts/internet.h"
#include "mysql/harness/net_ts/io_context.h"
#include "test/helpers.h"

namespace {

// What the socket works on. Nothing happens by itself: run() executes the
// completions, as an io_context would.
struct Io {
  std::string input;
  std::string output;
  std::function<void(std::error_code)> waiting_read;
  net::mutable_buffer read_buffer;
  std::deque<std::function<void()>> completions;
  bool closed_by_client{false};
  // counts the cancels: a send that waits when one comes sends nothing
  int cancels{0};

  void complete_read() {
    if (!waiting_read || (input.empty() && !closed_by_client)) return;
    completions.emplace_back([this, read = std::move(waiting_read)]() {
      if (input.empty()) {
        read(make_error_code(net::stream_errc::eof));
        return;
      }
      read(std::error_code{});
    });
    waiting_read = nullptr;
  }

  void run() {
    while (!completions.empty()) {
      auto completion = std::move(completions.front());
      completions.pop_front();
      completion();
    }
  }
};

class Socket {
 public:
  explicit Socket(Io *io) : io_{io} {}

  template <typename Option>
  stdx::expected<void, std::error_code> set_option(const Option &) {
    return {};
  }
  void set_parent(const char *) {}

  net::ip::tcp::socket &lower_layer() { return lower_socket(); }
  const net::ip::tcp::socket &lower_layer() const { return lower_socket(); }

  stdx::expected<void, std::error_code> close() { return {}; }
  stdx::expected<void, std::error_code> shutdown(
      net::socket_base::shutdown_type) {
    return {};
  }
  stdx::expected<void, std::error_code> cancel() {
    ++io_->cancels;
    if (io_->waiting_read) {
      io_->completions.emplace_back([read = std::move(io_->waiting_read)]() {
        read(make_error_code(std::errc::operation_canceled));
      });
      io_->waiting_read = nullptr;
    }
    return {};
  }

  // the connection's way to the "I/O thread"
  template <typename F>
  void post(F &&f) {
    io_->completions.emplace_back(std::forward<F>(f));
  }

  template <typename Buffers, typename Handler>
  void async_send(const Buffers &buffers, Handler &&handler) {
    std::string data;
    for (const auto &b : buffers) {
      const net::const_buffer cb = b;
      data.append(static_cast<const char *>(cb.data()), cb.size());
    }
    io_->completions.emplace_back(
        [io = io_, cancels = io_->cancels, data = std::move(data),
         h = std::forward<Handler>(handler)]() mutable {
          if (cancels != io->cancels) {
            h(make_error_code(std::errc::operation_canceled), size_t{0});
            return;
          }
          io->output += data;
          h(std::error_code{}, data.size());
        });
  }

  template <typename Handler>
  void async_receive(const net::mutable_buffer &buffer, Handler &&handler) {
    io_->waiting_read = [io = io_, buffer, h = std::forward<Handler>(handler)](
                            std::error_code ec) mutable {
      if (ec) {
        h(ec, size_t{0});
        return;
      }
      const size_t n = std::min(buffer.size(), io->input.size());
      std::memcpy(buffer.data(), io->input.data(), n);
      io->input.erase(0, n);
      h(std::error_code{}, n);
    };
    io_->complete_read();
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

  Io *io_;
};

using Connection = http::server::ServerConnection<Socket>;

// Keeps the request handlers until the test runs them, in the order it
// wants.
class HeldExecutor : public http::server::RequestExecutor {
 public:
  bool execute(Task task) override {
    if (stopped) return false;
    tasks.push_back(std::move(task));
    return true;
  }

  void run(size_t index) {
    auto task = std::move(tasks.at(index));
    tasks.erase(tasks.begin() + index);
    task();
  }

  std::vector<Task> tasks;
  bool stopped{false};
};

class Callbacks : public Connection::ConnectionStatusCallbacks {
 public:
  void on_connection_close(Connection::Parent *) override { closed = true; }
  void on_connection_io_error(Connection::Parent *,
                              const std::error_code &ec) override {
    // libcno's own words, as long as the error is its last one
    io_error_text = ec.message() + ": " + cno_error()->text;
  }
  uint64_t max_request_body_size() const override { return max_body; }
  uint64_t max_response_body_size() const override { return max_response; }
  void log_max_request_body_size_rejection(uint64_t,
                                           std::optional<uint64_t>) override {}
  void log_max_response_body_size_rejection(uint64_t, uint64_t) override {}

  bool http2_enabled() const override { return http2; }
  uint32_t http2_max_concurrent_streams() const override { return max_streams; }
  http::server::RequestExecutor *request_executor() override {
    return executor;
  }

  bool http2{true};
  uint64_t max_body{1 << 20};
  uint64_t max_response{1 << 22};
  uint32_t max_streams{100};
  http::server::RequestExecutor *executor{nullptr};
  bool closed{false};
  std::string io_error_text;
};

// Answers with the path and the body of the request, and for "/big" with a
// megabyte.
class EchoHandler : public http::server::RequestHandlerInterface {
 public:
  void route(http::base::Request &request) override {
    const auto path = request.get_uri().get_path();
    paths.push_back(path);
    if (const auto *host = request.get_input_headers().find(":authority")) {
      hosts.push_back(*host);
    }
    if (path == "/silent" || path == "/quick/silent") return;
    if (path == "/throw" || path == "/quick/throw") {
      throw std::runtime_error("handler failed");
    }

    std::string body = path == "/big"   ? std::string(1 << 20, 'b')
                       : path == "/mid" ? std::string(90000, 'm')
                                        : path + "|" + request.get_input_body();
    request.send_reply(200, "Ok", http::base::IOBuffer{std::move(body)});
  }

  // "/quick...": handled where the request is read
  Deferred route_or_defer(http::base::Request &request) override {
    if (request.get_uri().get_path().rfind("/quick", 0) == 0) {
      route(request);
      return {};
    }
    return RequestHandlerInterface::route_or_defer(request);
  }

  std::vector<std::string> paths;
  std::vector<std::string> hosts;
};

// An HTTP/2 client: libcno with what it wrote and what it got.
class Http2Client {
 public:
  struct Reply {
    int status{0};
    std::string body;
    bool complete{false};
  };

  Http2Client() {
    cno_init(&cno_, CNO_CLIENT);
    static const cno_vtable_t vtable = [] {
      cno_vtable_t v{};
      v.on_writev = [](void *self, const cno_buffer_t *buffers, size_t count) {
        for (size_t i = 0; i < count; ++i) {
          static_cast<Http2Client *>(self)->output.append(buffers[i].data,
                                                          buffers[i].size);
        }
        return 0;
      };
      v.on_message_head = [](void *self, uint32_t id,
                             const cno_message_t *message) {
        static_cast<Http2Client *>(self)->replies[id].status = message->code;
        return 0;
      };
      v.on_message_data = [](void *self, uint32_t id, const char *data,
                             size_t size) {
        static_cast<Http2Client *>(self)->replies[id].body.append(data, size);
        return 0;
      };
      v.on_message_tail = [](void *self, uint32_t id, const cno_tail_t *) {
        auto *client = static_cast<Http2Client *>(self);
        client->replies[id].complete = true;
        client->completed.push_back(id);
        return 0;
      };
      return v;
    }();
    cno_.cb_code = &vtable;
    cno_.cb_data = this;
    EXPECT_EQ(cno_begin(&cno_, CNO_HTTP2), CNO_OK);
  }

  ~Http2Client() { cno_fini(&cno_); }

  uint32_t request(const std::string &method, const std::string &path,
                   const std::string &body = "") {
    const uint32_t id = cno_next_stream(&cno_);
    EXPECT_EQ(try_request(method, path, body), CNO_OK);
    return id;
  }

  // a request whose body doesn't end
  uint32_t begin_upload(const std::string &path) {
    const uint32_t id = cno_next_stream(&cno_);
    EXPECT_EQ(try_request("POST", path, "", false), CNO_OK);
    return id;
  }

  // what libcno says to the request's head
  int try_request(const std::string &method, const std::string &path,
                  const std::string &body = "", const bool ends = true) {
    const uint32_t id = cno_next_stream(&cno_);
    cno_header_t headers[] = {
        {{":scheme", 7}, {"http", 4}, 0},
        {{":authority", 10}, {"example.test", 12}, 0},
    };
    cno_message_t message{};
    message.method = {method.data(), method.size()};
    message.path = {path.data(), path.size()};
    message.headers = headers;
    message.headers_len = 2;
    const int result =
        cno_write_head(&cno_, id, &message, ends && body.empty());
    if (result != CNO_OK) return result;
    if (!body.empty()) {
      // a body that fits into the server's window
      EXPECT_EQ(cno_write_data(&cno_, id, body.data(), body.size(), 1),
                static_cast<int>(body.size()));
    }
    return CNO_OK;
  }

  void reset(uint32_t id) {
    EXPECT_EQ(cno_write_reset(&cno_, id, CNO_RST_CANCEL), CNO_OK);
  }

  int consume(const std::string &data) {
    return cno_consume(&cno_, data.data(), data.size());
  }

  std::string output;
  std::map<uint32_t, Reply> replies;
  // the streams in the order their replies were complete
  std::vector<uint32_t> completed;

 private:
  cno_connection_t cno_;
};

class Http2ServerConnection : public ::testing::Test {
 protected:
  void SetUp() override { allowed_methods.set(); }

  void start() {
    connection = std::make_unique<Connection>(Socket{&io}, &allowed_methods,
                                              &handler, &callbacks);
    connection->start();
  }

  // Let the bytes flow until neither side has more to say.
  void exchange() {
    for (int round = 0; round < 10000; ++round) {
      if (!client.output.empty()) {
        io.input += std::exchange(client.output, {});
        io.complete_read();
      }
      io.run();
      if (callbacks.closed) connection.reset();
      if (io.output.empty() && client.output.empty()) return;
      ASSERT_EQ(client.consume(std::exchange(io.output, {})), CNO_OK)
          << cno_error()->text
          << "; the server's error: " << callbacks.io_error_text;
    }
    FAIL() << "the connection doesn't come to rest";
  }

  Io io;
  http::base::method::Bitset allowed_methods;
  Callbacks callbacks;
  EchoHandler handler;
  HeldExecutor executor;
  Http2Client client;
  std::unique_ptr<Connection> connection;
};

TEST_F(Http2ServerConnection, a_request_is_answered) {
  start();
  const auto id = client.request("GET", "/a");
  exchange();

  ASSERT_TRUE(client.replies[id].complete);
  EXPECT_EQ(client.replies[id].status, 200);
  EXPECT_EQ(client.replies[id].body, "/a|");
  EXPECT_FALSE(callbacks.closed);
}

// where the request router looks for the host of a request
TEST_F(Http2ServerConnection, the_host_is_the_authority) {
  start();
  client.request("GET", "/a");
  exchange();

  ASSERT_EQ(handler.hosts.size(), 1u);
  EXPECT_EQ(handler.hosts[0], "example.test");
}

TEST_F(Http2ServerConnection, a_request_body_arrives) {
  start();
  const std::string body(50000, 'q');  // in several DATA frames
  const auto id = client.request("POST", "/upload", body);
  exchange();

  ASSERT_TRUE(client.replies[id].complete);
  EXPECT_EQ(client.replies[id].body, "/upload|" + body);
}

// more than the client's flow-control window takes at once
TEST_F(Http2ServerConnection, a_big_response_arrives_whole) {
  start();
  const auto id = client.request("GET", "/big");
  exchange();

  ASSERT_TRUE(client.replies[id].complete);
  EXPECT_EQ(client.replies[id].body, std::string(1 << 20, 'b'));
}

TEST_F(Http2ServerConnection, big_responses_share_the_connection) {
  callbacks.executor = &executor;
  start();
  const auto first = client.request("GET", "/big");
  const auto second = client.request("GET", "/big");
  exchange();
  ASSERT_EQ(executor.tasks.size(), 2u);
  executor.run(0);
  executor.run(0);
  exchange();

  EXPECT_EQ(client.replies[first].body.size(), size_t{1} << 20);
  EXPECT_EQ(client.replies[second].body.size(), size_t{1} << 20);
  EXPECT_TRUE(client.replies[first].complete);
  EXPECT_TRUE(client.replies[second].complete);
}

// The point of it all: a request that takes long holds up only its stream.
TEST_F(Http2ServerConnection, a_later_request_is_answered_first) {
  callbacks.executor = &executor;
  start();
  const auto slow = client.request("GET", "/slow");
  exchange();
  ASSERT_EQ(executor.tasks.size(), 1u);  // with its handler, not answered

  const auto fast = client.request("GET", "/fast");
  exchange();
  ASSERT_EQ(executor.tasks.size(), 2u);
  executor.run(1);
  exchange();

  EXPECT_TRUE(client.replies[fast].complete);
  EXPECT_EQ(client.replies[fast].body, "/fast|");
  EXPECT_FALSE(client.replies[slow].complete);

  executor.run(0);
  exchange();

  EXPECT_TRUE(client.replies[slow].complete);
  EXPECT_EQ(client.replies[slow].body, "/slow|");
  EXPECT_EQ(client.completed, (std::vector<uint32_t>{fast, slow}));
}

TEST_F(Http2ServerConnection, a_handler_that_throws_inline_answers_500) {
  start();  // no executor: the handlers run in libcno's callback
  const auto failed = client.request("GET", "/throw");
  const auto fine = client.request("GET", "/a");
  exchange();

  EXPECT_EQ(client.replies[failed].status, 500);
  EXPECT_EQ(client.replies[fine].body, "/a|");
  EXPECT_FALSE(callbacks.closed);
}

// Each stream has a request body of its own; together they have a limit.
TEST_F(Http2ServerConnection, the_request_bodies_of_a_connection_are_limited) {
  callbacks.executor = &executor;
  callbacks.max_body = 10000;
  start();
  const std::string body(9000, 'q');
  std::vector<uint32_t> held;
  for (int i = 0; i < 4; ++i) held.push_back(client.request("POST", "/", body));
  exchange();
  ASSERT_EQ(executor.tasks.size(), 4u);  // 36000 bytes wait for a handler

  const auto over = client.request("POST", "/over", body);
  exchange();
  EXPECT_EQ(executor.tasks.size(), 4u);
  EXPECT_EQ(client.replies[over].status, 503);
  EXPECT_FALSE(callbacks.closed);

  while (!executor.tasks.empty()) executor.run(0);
  exchange();
  for (const auto id : held) EXPECT_EQ(client.replies[id].status, 200);

  const auto later = client.request("POST", "/later", body);
  exchange();
  ASSERT_EQ(executor.tasks.size(), 1u);
  executor.run(0);
  exchange();
  EXPECT_EQ(client.replies[later].body, "/later|" + body);
}

// A request that can't take long doesn't go to a request thread.
TEST_F(Http2ServerConnection, a_quick_request_is_answered_at_once) {
  callbacks.executor = &executor;
  start();
  const auto slow = client.request("GET", "/slow");
  const auto quick = client.request("GET", "/quick");
  const auto silent = client.request("GET", "/quick/silent");
  exchange();

  ASSERT_EQ(executor.tasks.size(), 1u);
  EXPECT_EQ(client.replies[quick].body, "/quick|");
  EXPECT_EQ(client.replies[silent].status, 500);
  EXPECT_FALSE(client.replies[slow].complete);

  executor.run(0);
  exchange();
  EXPECT_EQ(client.replies[slow].body, "/slow|");
}

TEST_F(Http2ServerConnection, a_request_nobody_can_run_answers_503) {
  callbacks.executor = &executor;
  executor.stopped = true;
  start();
  const auto refused = client.request("GET", "/a");
  exchange();

  EXPECT_TRUE(executor.tasks.empty());
  EXPECT_TRUE(client.replies[refused].complete);
  EXPECT_EQ(client.replies[refused].status, 503);

  // and it doesn't count as one that is still worked on
  executor.stopped = false;
  const auto taken = client.request("GET", "/b");
  exchange();
  ASSERT_EQ(executor.tasks.size(), 1u);
  executor.run(0);
  exchange();
  EXPECT_EQ(client.replies[taken].body, "/b|");
}

TEST_F(Http2ServerConnection, a_request_the_client_gave_up_is_not_run) {
  callbacks.executor = &executor;
  start();
  const auto id = client.request("GET", "/a");
  exchange();
  client.reset(id);
  exchange();
  ASSERT_EQ(executor.tasks.size(), 1u);
  executor.run(0);
  exchange();

  EXPECT_TRUE(handler.paths.empty());
  EXPECT_FALSE(client.replies[id].complete);
  EXPECT_FALSE(callbacks.closed);
}

TEST_F(Http2ServerConnection, a_reply_after_the_connection_is_gone_is_dropped) {
  callbacks.executor = &executor;
  start();
  client.request("GET", "/a");
  exchange();
  ASSERT_EQ(executor.tasks.size(), 1u);

  io.closed_by_client = true;
  io.complete_read();
  io.run();
  ASSERT_TRUE(callbacks.closed);
  connection.reset();

  // the request is still there for its handler, the connection isn't
  executor.run(0);
  io.run();
  EXPECT_TRUE(handler.paths.empty());
}

TEST_F(Http2ServerConnection, a_handler_that_throws_answers_500) {
  callbacks.executor = &executor;
  start();
  const auto failed = client.request("GET", "/throw");
  const auto silent = client.request("GET", "/silent");
  exchange();
  executor.run(0);
  executor.run(0);
  exchange();

  EXPECT_EQ(client.replies[failed].status, 500);
  EXPECT_EQ(client.replies[silent].status, 500);
  EXPECT_FALSE(callbacks.closed);
}

// A client that ends its streams at once could otherwise have any number of
// requests with their handlers.
TEST_F(Http2ServerConnection, requests_left_behind_count_against_the_limit) {
  callbacks.executor = &executor;
  callbacks.max_streams = 2;
  start();
  for (int i = 0; i < 2; ++i) {
    const auto id = client.request("GET", "/a");
    exchange();
    client.reset(id);
    exchange();
  }
  ASSERT_EQ(executor.tasks.size(), 2u);

  const auto refused = client.request("GET", "/a");
  exchange();
  EXPECT_EQ(executor.tasks.size(), 2u);
  EXPECT_EQ(client.replies[refused].status, 503);

  executor.run(0);
  executor.run(0);
  const auto accepted = client.request("GET", "/a");
  exchange();
  ASSERT_EQ(executor.tasks.size(), 1u);
  executor.run(0);
  exchange();
  EXPECT_EQ(client.replies[accepted].status, 200);
}

// A client that opens many streams and doesn't read would otherwise have a
// response kept for each.
TEST_F(Http2ServerConnection, the_responses_kept_for_a_client_are_limited) {
  callbacks.max_response = 100000;  // 400000 for the connection
  start();
  // all in one read: the client takes nothing before the last is answered
  std::vector<uint32_t> ids;
  for (int i = 0; i < 6; ++i) ids.push_back(client.request("GET", "/mid"));
  exchange();

  int whole = 0;
  int refused = 0;
  for (const auto id : ids) {
    ASSERT_TRUE(client.replies[id].complete);
    if (client.replies[id].status == 503) {
      ++refused;
    } else {
      EXPECT_EQ(client.replies[id].body.size(), 90000u);
      ++whole;
    }
  }
  EXPECT_EQ(whole, 4);
  EXPECT_EQ(refused, 2);
  EXPECT_FALSE(callbacks.closed);

  // the client took them: there is room again
  const auto later = client.request("GET", "/mid");
  exchange();
  EXPECT_EQ(client.replies[later].body.size(), 90000u);
}

// A response that went out in parts is not counted any more.
TEST_F(Http2ServerConnection, responses_that_are_out_leave_the_limit) {
  callbacks.executor = &executor;
  callbacks.max_response = 100000;  // 400000 for the connection
  start();
  for (int i = 0; i < 12; ++i) {
    // more than the client's window takes at once
    const auto id = client.request("GET", "/mid");
    exchange();
    ASSERT_EQ(executor.tasks.size(), 1u);
    executor.run(0);
    exchange();
    ASSERT_TRUE(client.replies[id].complete);
    EXPECT_EQ(client.replies[id].status, 200) << "request " << i;
    EXPECT_EQ(client.replies[id].body.size(), 90000u);
  }
}

TEST_F(Http2ServerConnection, a_stopped_connection_answers_what_it_has) {
  callbacks.executor = &executor;
  start();
  const auto id = client.request("GET", "/a");
  exchange();
  ASSERT_EQ(executor.tasks.size(), 1u);

  connection->stop();
  exchange();
  EXPECT_FALSE(callbacks.closed);
  // the client was told (GOAWAY) and opens no new stream
  EXPECT_NE(client.try_request("GET", "/b"), CNO_OK);

  executor.run(0);
  exchange();
  EXPECT_TRUE(client.replies[id].complete);
  EXPECT_EQ(client.replies[id].body, "/a|");
  EXPECT_TRUE(callbacks.closed);
}

TEST_F(Http2ServerConnection, a_stopped_connection_without_requests_closes) {
  start();
  const auto id = client.request("GET", "/a");
  exchange();
  ASSERT_TRUE(client.replies[id].complete);

  connection->stop();
  exchange();
  EXPECT_TRUE(callbacks.closed);
}

TEST_F(Http2ServerConnection, a_stopped_connection_drops_unfinished_requests) {
  callbacks.executor = &executor;
  start();
  client.begin_upload("/upload");
  exchange();

  connection->stop();
  exchange();
  EXPECT_TRUE(executor.tasks.empty());
  EXPECT_TRUE(callbacks.closed);
}

// The server stops its connections more than once.
TEST_F(Http2ServerConnection, a_second_stop_still_waits_for_the_answer) {
  callbacks.executor = &executor;
  start();
  const auto id = client.request("GET", "/a");
  exchange();

  connection->stop();
  exchange();
  connection->stop();
  exchange();
  EXPECT_FALSE(callbacks.closed);

  executor.run(0);
  exchange();
  EXPECT_EQ(client.replies[id].body, "/a|");
  EXPECT_TRUE(callbacks.closed);
}

TEST_F(Http2ServerConnection, the_stream_limit_is_announced) {
  callbacks.executor = &executor;
  callbacks.max_streams = 2;
  start();
  exchange();  // the client learns the limit from the server's settings
  client.request("GET", "/a");
  client.request("GET", "/b");
  exchange();
  EXPECT_EQ(executor.tasks.size(), 2u);

  // libcno's client keeps to the limit it was told
  EXPECT_LT(client.try_request("GET", "/c"), 0);
  EXPECT_EQ(cno_error()->code, CNO_ERRNO_WOULD_BLOCK);
}

TEST_F(Http2ServerConnection, without_http2_the_preface_is_not_http2) {
  callbacks.http2 = false;
  start();
  client.request("GET", "/a");
  io.input += std::exchange(client.output, {});
  io.complete_read();
  io.run();

  EXPECT_TRUE(handler.paths.empty());
  // not the settings frame an HTTP/2 server starts with
  EXPECT_NE(io.output.substr(0, 9), std::string("\0\0\0\4\0\0\0\0\0", 9));
}

// HTTP/1 with the handlers away from the I/O thread

class Http1HeldHandlers : public Http2ServerConnection {
 protected:
  void SetUp() override {
    Http2ServerConnection::SetUp();
    callbacks.executor = &executor;
    start();
  }

  void send(const std::string &data) {
    io.input += data;
    io.complete_read();
    io.run();
    if (callbacks.closed) connection.reset();
  }

  static size_t count(const std::string &text, const std::string &what) {
    size_t n = 0;
    for (auto pos = text.find(what); pos != std::string::npos;
         pos = text.find(what, pos + what.size())) {
      ++n;
    }
    return n;
  }
};

TEST_F(Http1HeldHandlers, the_response_comes_when_the_handler_is_done) {
  send("GET /a HTTP/1.1\r\nHost: h\r\n\r\n");
  ASSERT_EQ(executor.tasks.size(), 1u);
  EXPECT_TRUE(io.output.empty());

  executor.run(0);
  io.run();
  EXPECT_EQ(io.output.substr(0, 15), "HTTP/1.1 200 Ok");
  EXPECT_NE(io.output.find("/a|"), std::string::npos);
  EXPECT_FALSE(callbacks.closed);
  // the Host header, where the request router looks for it
  EXPECT_EQ(handler.hosts, (std::vector<std::string>{"h"}));

  // and the connection reads on
  io.output.clear();
  send("GET /b HTTP/1.1\r\nHost: h\r\n\r\n");
  ASSERT_EQ(executor.tasks.size(), 1u);
  executor.run(0);
  io.run();
  EXPECT_NE(io.output.find("/b|"), std::string::npos);
}

TEST_F(Http1HeldHandlers, a_quick_request_is_answered_at_once) {
  send("GET /quick HTTP/1.1\r\nHost: h\r\n\r\n");
  EXPECT_TRUE(executor.tasks.empty());
  EXPECT_NE(io.output.find("/quick|"), std::string::npos);

  // and the connection reads on
  io.output.clear();
  send(
      "GET /quick/2 HTTP/1.1\r\nHost: h\r\n\r\n"
      "GET /b HTTP/1.1\r\nHost: h\r\n\r\n");
  EXPECT_NE(io.output.find("/quick/2|"), std::string::npos);
  ASSERT_EQ(executor.tasks.size(), 1u);
  executor.run(0);
  io.run();
  EXPECT_NE(io.output.find("/b|"), std::string::npos);
}

// With request threads a handler's exception is its request's, also where
// the request is read.
TEST_F(Http1HeldHandlers, a_quick_request_that_throws_answers_500) {
  send("GET /quick/throw HTTP/1.1\r\nHost: h\r\n\r\n");
  EXPECT_TRUE(executor.tasks.empty());
  EXPECT_NE(io.output.find("HTTP/1.1 500"), std::string::npos);
  EXPECT_FALSE(callbacks.closed);
}

TEST_F(Http1HeldHandlers, a_request_nobody_can_run_answers_503) {
  executor.stopped = true;
  send("GET /a HTTP/1.1\r\nHost: h\r\n\r\n");
  EXPECT_TRUE(executor.tasks.empty());
  EXPECT_EQ(io.output.substr(0, 12), "HTTP/1.1 503");

  // and the connection doesn't wait for a handler
  executor.stopped = false;
  io.output.clear();
  send("GET /b HTTP/1.1\r\nHost: h\r\n\r\n");
  ASSERT_EQ(executor.tasks.size(), 1u);
  executor.run(0);
  io.run();
  EXPECT_NE(io.output.find("/b|"), std::string::npos);
}

TEST_F(Http1HeldHandlers, pipelined_requests_are_handled_one_by_one) {
  send(
      "GET /a HTTP/1.1\r\nHost: h\r\n\r\n"
      "GET /b HTTP/1.1\r\nHost: h\r\n\r\n"
      "GET /c HTTP/1.1\r\nHost: h\r\n\r\n");
  for (const char *path : {"/a|", "/b|", "/c|"}) {
    SCOPED_TRACE(path);
    ASSERT_EQ(executor.tasks.size(), 1u);
    executor.run(0);
    io.run();
    EXPECT_NE(io.output.find(path), std::string::npos);
  }
  EXPECT_EQ(count(io.output, "HTTP/1.1 200 Ok"), 3u);
  EXPECT_EQ(handler.paths, (std::vector<std::string>{"/a", "/b", "/c"}));
  EXPECT_FALSE(callbacks.closed);
}

TEST_F(Http1HeldHandlers, connection_close_closes_after_the_response) {
  send("GET /a HTTP/1.1\r\nHost: h\r\nConnection: close\r\n\r\n");
  ASSERT_EQ(executor.tasks.size(), 1u);
  EXPECT_FALSE(callbacks.closed);

  executor.run(0);
  io.run();
  EXPECT_NE(io.output.find("/a|"), std::string::npos);
  EXPECT_TRUE(callbacks.closed);
}

// Server::stop() while a handler works: the response still goes out, then
// the connection closes instead of reading on.
TEST_F(Http1HeldHandlers, a_stopped_connection_closes_after_the_response) {
  send("GET /a HTTP/1.1\r\nHost: h\r\n\r\n");
  ASSERT_EQ(executor.tasks.size(), 1u);
  connection->stop();
  io.run();
  EXPECT_FALSE(callbacks.closed);

  executor.run(0);
  io.run();
  EXPECT_NE(io.output.find("/a|"), std::string::npos);
  EXPECT_TRUE(callbacks.closed);
}

TEST_F(Http1HeldHandlers, a_stop_does_not_cut_off_a_response_being_sent) {
  send("GET /a HTTP/1.1\r\nHost: h\r\n\r\n");
  executor.run(0);
  // write the response; its send waits
  auto write = std::move(io.completions.front());
  io.completions.pop_front();
  write();
  ASSERT_FALSE(io.completions.empty());
  EXPECT_TRUE(io.output.empty());

  connection->stop();
  io.run();
  EXPECT_NE(io.output.find("/a|"), std::string::npos);
  EXPECT_TRUE(callbacks.closed);
}

TEST_F(Http1HeldHandlers, a_handler_that_throws_answers_500) {
  send("GET /throw HTTP/1.1\r\nHost: h\r\n\r\n");
  ASSERT_EQ(executor.tasks.size(), 1u);
  executor.run(0);
  io.run();
  EXPECT_EQ(io.output.substr(0, 12), "HTTP/1.1 500");
}

// The pool itself

TEST(RequestThreadPool, tasks_run_side_by_side) {
  http::server::RequestThreadPool pool(2);
  std::mutex mutex;
  std::condition_variable changed;
  int running = 0;
  int finished = 0;

  // Each task waits for the other one: with one thread they would not end.
  for (int i = 0; i < 2; ++i) {
    EXPECT_TRUE(pool.execute([&]() {
      std::unique_lock<std::mutex> lock(mutex);
      ++running;
      changed.notify_all();
      changed.wait(lock, [&]() { return running == 2; });
      ++finished;
      changed.notify_all();
    }));
  }
  std::unique_lock<std::mutex> lock(mutex);
  EXPECT_TRUE(changed.wait_for(lock, std::chrono::seconds(30),
                               [&]() { return finished == 2; }));
}

TEST(RequestThreadPool, stop_drops_what_waits_and_takes_nothing_new) {
  http::server::RequestThreadPool pool(1);
  std::mutex mutex;
  std::condition_variable changed;
  bool started = false;
  bool release = false;
  std::atomic<int> ran{0};

  EXPECT_TRUE(pool.execute([&]() {
    std::unique_lock<std::mutex> lock(mutex);
    started = true;
    changed.notify_all();
    changed.wait(lock, [&]() { return release; });
    ++ran;
  }));
  EXPECT_TRUE(pool.execute([&]() { ++ran; }));
  {
    std::unique_lock<std::mutex> lock(mutex);
    ASSERT_TRUE(changed.wait_for(lock, std::chrono::seconds(30),
                                 [&]() { return started; }));
  }

  std::thread stopper([&]() { pool.stop(); });
  {
    // stop() takes the waiting task away before it waits for the running one
    std::unique_lock<std::mutex> lock(mutex);
    release = true;
    changed.notify_all();
  }
  stopper.join();
  EXPECT_FALSE(pool.execute([&]() { ++ran; }));

  // 1, or 2 if the first task ended before stop() got to the queue
  EXPECT_GE(ran.load(), 1);
  EXPECT_LE(ran.load(), 2);
}

}  // namespace

int main(int argc, char *argv[]) {
  init_test_logger();
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
