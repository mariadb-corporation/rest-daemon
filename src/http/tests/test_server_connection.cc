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

#include <gtest/gtest.h>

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

// restd: the requests with an invalid URI and a rejected body ended the
// process with an uncaught mysqlrouter::URIError (found by
// fuzz/http_request_fuzz); an unknown method was shifted and indexed out of
// range (undefined behaviour).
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

}  // namespace

int main(int argc, char *argv[]) {
  init_test_logger();
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
