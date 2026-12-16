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

// The bytes a client sends on an HTTP connection, handled by the HTTP
// server's own connection class (http::server::ServerConnection) on a fake
// socket (src/http/tests/server_connection_driver.h): libcno in HTTP/1 mode
// (HTTP/2 is not reachable: the prior-knowledge preface is refused and
// libcno's default refusal of `Upgrade: h2c` is never changed), the server's
// checks of the method, the body headers and the body size, the request
// object with its URI, and the reply. The request handler reads the request
// as a REST handler does and answers with a body, so the writing side runs
// too. The input is delivered in reads of the size its first byte gives
// (1..256 bytes), the way a socket returns what has arrived.
//
// Checked: no crash, no undefined behaviour, no exception in the
// connection's callbacks (they catch it and close the connection without a
// reply, see src/http/src/http/cno/callback_init.cc; a client should get a
// 4xx instead); a request reaches the handler with at most
// max_request_body_size body bytes.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <system_error>

#include "fuzz_util.h"
#include "server_connection_driver.h"

namespace {

constexpr uint64_t kMaxRequestBody = 4096;

// Reads the request as the REST handlers do, then answers it.
class Handler : public http::server::RequestHandlerInterface {
 public:
  void route(http::base::Request &request) override {
    const auto &uri = request.get_uri();
    (void)uri.get_path();
    (void)uri.get_query_elements();
    (void)request.get_input_headers().find_cstr("Authorization");
    (void)request.get_input_headers().find_cstr("Cookie");
    const auto &body = request.get_input_body();
    MRSD_FUZZ_CHECK(body.size() <= kMaxRequestBody,
                    "body bytes: " + std::to_string(body.size()));

    request.get_output_headers().add("Content-Type", "application/json");
    auto &out = request.get_output_buffer();
    static const char kBody[] = "{\"items\":[]}";
    out.add(kBody, sizeof(kBody) - 1);
    request.send_reply(200, "OK", out);
  }
};

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size < 1) return 0;
  const size_t read_size = static_cast<size_t>(data[0]) + 1;
  const std::string_view input(reinterpret_cast<const char *>(data + 1),
                               size - 1);
  Handler handler;
  std::error_code io_error;
  (void)http::test::run_server_connection(input, read_size, &handler,
                                          kMaxRequestBody, &io_error);
  MRSD_FUZZ_CHECK(!http::test::is_callback_exception(io_error),
                  std::string("exception in a libcno callback: ") +
                      cno_error()->text);
  return 0;
}
