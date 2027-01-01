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

// Requests a client may send, through the HTTP server's connection class on a
// fake socket (server_connection_driver.h): the reply, and no exception out
// of the connection, which in the server ends the process.

#include <stdexcept>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include "http/base/details/owned_buffer.h"
#include "server_connection_driver.h"
#include "test/helpers.h"

namespace {

class OkHandler : public http::server::RequestHandlerInterface {
 public:
  void route(http::base::Request &request) override {
    ++calls;
    (void)request.get_uri().get_path();
    request.send_reply(200);
  }

  int calls{0};
};

std::string status_line(const std::string &reply) {
  return reply.substr(0, reply.find("\r\n"));
}

struct RequestCase {
  const char *name;
  const char *request;
  const char *status_line;
  int handler_calls;
};

class ServerConnectionRequest : public ::testing::TestWithParam<RequestCase> {};

TEST_P(ServerConnectionRequest, reply) {
  const auto &param = GetParam();
  // in one read, and byte by byte
  for (size_t read_size : {size_t{512}, size_t{1}}) {
    SCOPED_TRACE("read size " + std::to_string(read_size));
    OkHandler handler;
    std::string reply;
    ASSERT_NO_THROW(reply = http::test::run_server_connection(
                        param.request, read_size, &handler, 4096));
    EXPECT_EQ(status_line(reply), param.status_line) << reply;
    EXPECT_EQ(handler.calls, param.handler_calls);
  }
}

// restd: a rejected body is answered without parsing an invalid URI; an
// unknown method is answered 501.
INSTANTIATE_TEST_SUITE_P(
    Spec, ServerConnectionRequest,
    ::testing::Values(
        RequestCase{"get", "GET /a?b=c HTTP/1.1\r\nHost: h\r\n\r\n",
                    "HTTP/1.1 200 Ok", 1},
        RequestCase{"invalid_uri", "GET /%zz HTTP/1.1\r\nHost: h\r\n\r\n",
                    "HTTP/1.1 400 Bad Request", 0},
        RequestCase{"invalid_uri_body_too_large",
                    "GET /%zz HTTP/1.1\r\nHost: h\r\n"
                    "Content-Length: 99999999999\r\n\r\n",
                    "HTTP/1.1 413 Payload Too Large", 0},
        RequestCase{"invalid_uri_content_length_and_chunked",
                    "POST /%zz HTTP/1.1\r\nHost: h\r\nContent-Length: 4\r\n"
                    "Transfer-Encoding: chunked\r\n\r\n0\r\n\r\n",
                    "HTTP/1.1 400 Bad Request", 0},
        RequestCase{"body_too_large",
                    "POST /a HTTP/1.1\r\nHost: h\r\n"
                    "Content-Length: 99999999999\r\n\r\n",
                    "HTTP/1.1 413 Payload Too Large", 0},
        RequestCase{"unknown_method", "FOO /a HTTP/1.1\r\nHost: h\r\n\r\n",
                    "HTTP/1.1 501 Not Implemented", 0}),
    [](const auto &info) { return std::string(info.param.name); });

class ThrowingHandler : public http::server::RequestHandlerInterface {
 public:
  void route(http::base::Request &) override {
    throw std::runtime_error("handler failed");
  }
};

// restd: an exception from a handler (or anything else libcno calls back)
// closes the connection instead of unwinding through libcno, which ends the
// process.
TEST(ServerConnection, exception_in_handler_closes_the_connection) {
  ThrowingHandler handler;
  std::string reply;
  std::error_code io_error;
  ASSERT_NO_THROW(reply = http::test::run_server_connection(
                      "GET /a HTTP/1.1\r\nHost: h\r\n\r\n"
                      "GET /b HTTP/1.1\r\nHost: h\r\n\r\n",
                      512, &handler, 4096, &io_error));
  EXPECT_EQ(reply, "");
  EXPECT_TRUE(http::test::is_callback_exception(io_error)) << io_error;
}

// restd: the driver with the request handlers kept for later, as the fuzz
// target http_streams_fuzz uses it: an HTTP/2 request is answered when the
// held handler runs, between the steps of the connection.
TEST(ServerConnection, driver_runs_held_handlers_of_http2_requests) {
  using namespace std::string_literals;
  // the preface, an empty SETTINGS frame, and HEADERS of stream 1:
  // GET http://h/ with END_STREAM and END_HEADERS
  const auto input =
      "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"s +
      "\x00\x00\x00\x04\x00\x00\x00\x00\x00"s +
      "\x00\x00\x06\x01\x05\x00\x00\x00\x01\x82\x86\x84\x01\x01h"s;

  OkHandler handler;
  http::test::HeldExecutor held;
  bool ran = false;
  http::test::ConnectionRunOptions options;
  options.executor = &held;
  options.after_step = [&](http::test::FakeServerConnection &, size_t) {
    if (held.tasks.empty()) return;
    EXPECT_EQ(handler.calls, 0);
    ran = held.run_one();
  };
  std::error_code io_error;
  const auto reply = http::test::run_server_connection(
      input, 512, &handler, 4096, &io_error, options);

  EXPECT_EQ(handler.calls, 1);
  EXPECT_TRUE(ran);
  // the response's HEADERS frame of stream 1 (type 1; END_STREAM and
  // END_HEADERS: the answer has no body)
  EXPECT_NE(reply.find("\x01\x05\x00\x00\x00\x01"s), std::string::npos);
  EXPECT_FALSE(http::test::is_callback_exception(io_error)) << io_error;
}

// restd: with when_idle the driver's client waits for its answers: the
// handlers run when the connection has nothing else to do, and the client
// closes after that. Without it the client closes after its last byte and
// the run ends there, as the server deletes a connection that closed: the
// handler is still held.
TEST(ServerConnection, driver_client_waits_for_held_handlers) {
  using namespace std::string_literals;
  const auto input =
      "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"s +
      "\x00\x00\x00\x04\x00\x00\x00\x00\x00"s +
      "\x00\x00\x06\x01\x05\x00\x00\x00\x01\x82\x86\x84\x01\x01h"s;
  const auto k_response_head = "\x01\x05\x00\x00\x00\x01"s;

  for (const bool client_waits : {true, false}) {
    SCOPED_TRACE(client_waits ? "client waits" : "client closes");
    OkHandler handler;
    http::test::HeldExecutor held;
    http::test::ConnectionRunOptions options;
    options.executor = &held;
    if (client_waits) options.when_idle = [&] { return held.run_one(); };
    const auto reply = http::test::run_server_connection(
        input, 512, &handler, 4096, nullptr, options);

    EXPECT_EQ(handler.calls, client_waits ? 1 : 0);
    EXPECT_EQ(held.tasks.size(), client_waits ? 0u : 1u);
    EXPECT_EQ(reply.find(k_response_head) != std::string::npos, client_waits);
  }
}

// restd: a request the server refuses itself (here for its URI) closes the
// connection with an error of its own. It used to leave libcno's last error
// as it was: an invalid Content-Length of an earlier connection on the thread
// made the connection answer the refused request again (libcno refuses the
// second response), and that refusal was reported for the next refused
// request, as if a callback had thrown.
TEST(ServerConnection, refused_request_reports_its_own_error) {
  OkHandler handler;
  (void)http::test::run_server_connection(
      "GET /a HTTP/1.1\r\nHost: h\r\nContent-Length: 1\r\n"
      "Content-Length: 2\r\n\r\n",
      512, &handler, 4096);
  for (int i = 0; i < 2; ++i) {
    SCOPED_TRACE("refused request " + std::to_string(i + 1));
    std::string reply;
    std::error_code io_error;
    ASSERT_NO_THROW(reply = http::test::run_server_connection(
                        "GET /%zz HTTP/1.1\r\nHost: h\r\n\r\n", 512, &handler,
                        4096, &io_error));
    EXPECT_EQ(status_line(reply), "HTTP/1.1 400 Bad Request") << reply;
    EXPECT_EQ(reply.find("HTTP/1.1", 1), std::string::npos) << reply;
    EXPECT_FALSE(http::test::is_callback_exception(io_error)) << io_error;
  }
  EXPECT_EQ(handler.calls, 0);
}

// restd: data written after part of a buffer was sent goes after the data
// still to send (it went to the start of the buffer, over unsent data, and
// data()/size() then reached past the buffer's end).
TEST(OwnedBuffer, write_after_partial_send) {
  http::base::details::owned_buffer buffer(16);
  const auto write = [&buffer](std::string_view s) {
    return buffer.write(reinterpret_cast<const uint8_t *>(s.data()), s.size());
  };
  const auto contents = [&buffer]() {
    return std::string(static_cast<const char *>(buffer.data()), buffer.size());
  };

  EXPECT_EQ(write("0123456789"), 10u);
  buffer += 8;  // a send took 8 bytes
  EXPECT_EQ(contents(), "89");
  EXPECT_EQ(buffer.space_left(), 6u);

  EXPECT_EQ(write("abcdefgh"), 6u);  // only what fits after "89"
  EXPECT_EQ(contents(), "89abcdef");
  EXPECT_EQ(buffer.space_left(), 0u);

  buffer += 8;  // all sent: the whole buffer is free again
  EXPECT_TRUE(buffer.empty());
  EXPECT_EQ(buffer.space_left(), 16u);
  EXPECT_EQ(write("xy"), 2u);
  EXPECT_EQ(contents(), "xy");
}

}  // namespace

int main(int argc, char *argv[]) {
  init_test_logger();
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
