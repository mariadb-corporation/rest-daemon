/*
  Copyright (c) 2024, 2026, Oracle and/or its affiliates.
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

#ifndef ROUTER_SRC_HTTP_SRC_HTTP_SERVER_CONNECTION_H_
#define ROUTER_SRC_HTTP_SRC_HTTP_SERVER_CONNECTION_H_

#include <atomic>
#include <charconv>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "http/base/connection.h"
#include "http/base/headers.h"
#include "http/server/http_counters.h"
#include "http/server/request.h"
#include "http/server/request_executor.h"
#include "http/server/request_handler_interface.h"
#include "mysql/harness/net_ts/executor.h"
#include "mysqlrouter/http_server_lib_export.h"
#include "mysqlrouter/uri.h"
#include "tls/tls_stream.h"

namespace http {
namespace server {

constexpr uint32_t kDefaultHttp2MaxConcurrentStreams{100};

namespace impl {

/**
 * The protocol the TLS handshake chose (ALPN), empty if none.
 *
 * @retval std::nullopt the socket isn't a TLS socket
 */
template <typename Socket>
std::optional<std::string> negotiated_protocol(Socket &) {
  return std::nullopt;
}

template <typename LowerLayer>
std::optional<std::string> negotiated_protocol(
    net::tls::TlsStream<LowerLayer> &socket) {
  return socket.negotiated_protocol();
}

/**
 * Run `f` on the thread that does the socket's I/O.
 *
 * A socket with a post() of its own (the tests' fake socket) is asked;
 * every other one is a TCP socket, or has one below.
 */
template <typename Socket, typename F>
auto post_to_io_thread(Socket &socket, F &&f, int)
    -> decltype(socket.post(std::forward<F>(f)), void()) {
  socket.post(std::forward<F>(f));
}

template <typename Socket, typename F>
void post_to_io_thread(Socket &socket, F &&f, long) {
  net::post(http::base::impl::get_socket(&socket)->get_executor(),
            std::forward<F>(f));
}

}  // namespace impl

/**
 * What a request can still reach of its connection.
 *
 * A request handler runs on a thread of its own (RequestExecutor) and may
 * finish after the client closed the connection. The request holds this
 * instead of the connection; the connection takes itself out when it goes.
 */
struct ConnectionLink {
  std::mutex mutex;
  // guarded by `mutex`; nullptr once the connection is gone
  http::base::ConnectionInterface *connection{nullptr};
  // set before the first request
  std::string peer_address;
  uint16_t peer_port{0};
  // requests whose handler has not returned yet
  std::atomic<uint32_t> requests_in_flight{0};
};

template <typename Socket>
class ServerConnection : public http::base::Connection<Socket> {
 public:
  using Parent = http::base::Connection<Socket>;
  using SessionId = uint32_t;
  using Headers = typename Parent::Headers;

  class HTTP_SERVER_LIB_EXPORT ConnectionStatusCallbacks
      : public Parent::ConnectionStatusCallbacks {
   public:
    virtual uint64_t max_request_body_size() const = 0;
    virtual uint64_t max_response_body_size() const = 0;
    virtual void log_max_request_body_size_rejection(
        uint64_t max_request_body_size,
        std::optional<uint64_t> content_length) = 0;
    virtual void log_max_response_body_size_rejection(
        uint64_t max_response_body_size, uint64_t response_body_size) = 0;

    /**
     * Whether a client may speak HTTP/2: chosen in the TLS handshake (ALPN
     * "h2"), or without TLS by starting with the HTTP/2 preface.
     */
    virtual bool http2_enabled() const { return true; }
    /**
     * How many requests a client may have open at once on an HTTP/2
     * connection.
     */
    virtual uint32_t http2_max_concurrent_streams() const {
      return kDefaultHttp2MaxConcurrentStreams;
    }
    /**
     * Where the request handlers run. nullptr: on the connection's I/O
     * thread, one request of the thread's connections at a time.
     */
    virtual RequestExecutor *request_executor() { return nullptr; }
  };

 public:
  struct BodyHeadersValidationResult {
    bool has_transfer_encoding{false};
    bool has_content_length{false};
    bool invalid_content_length{false};
    std::optional<uint64_t> content_length;
  };

  ServerConnection(Socket s, base::method::Bitset *allowed_method,
                   RequestHandlerInterface *rhi,
                   ConnectionStatusCallbacks *connection_handler)
      : Parent(std::move(s), allowed_method, connection_handler,
               CNO_CONNECTION_KIND::CNO_SERVER, CNO_HTTP_VERSION::CNO_HTTP1,
               false),
        request_handler_{rhi},
        connection_handler_{connection_handler} {
    link_->connection = this;
    link_->peer_address = Parent::get_peer_address();
    link_->peer_port = Parent::get_peer_port();
  }

  ~ServerConnection() override {
    {
      std::lock_guard<std::mutex> lock(link_->mutex);
      link_->connection = nullptr;
    }
    for (auto &entry : sessions_) entry.second->cancelled = true;
  }

  static std::optional<uint64_t> parse_content_length(
      std::string_view content_length_value) {
    uint64_t content_length{};
    const auto *begin = content_length_value.data();
    const auto *end = begin + content_length_value.size();
    const auto [ptr, ec] = std::from_chars(begin, end, content_length);
    if (ec != std::errc{} || ptr != end) return std::nullopt;
    return content_length;
  }

  static bool body_size_exceeds_limit(uint64_t max_size, uint64_t current_size,
                                      size_t next_chunk_size) {
    if (current_size > max_size) return true;
    return next_chunk_size > (max_size - current_size);
  }

  static bool body_size_exceeds_limit(uint64_t limit, size_t body_size) {
    return body_size_exceeds_limit(limit, 0, body_size);
  }

  static void update_body_related_header(std::string_view name,
                                         std::string_view value,
                                         BodyHeadersValidationResult &result) {
    if (http::base::compare_case_insensitive(std::string{name},
                                             "Transfer-Encoding")) {
      result.has_transfer_encoding = true;
      return;
    }

    if (!http::base::compare_case_insensitive(std::string{name},
                                              "Content-Length")) {
      return;
    }

    result.has_content_length = true;

    const auto parsed = parse_content_length(value);
    if (!parsed.has_value()) {
      result.invalid_content_length = true;
      return;
    }

    if (!result.content_length.has_value()) {
      result.content_length = parsed;
    } else if (*result.content_length != *parsed) {
      result.invalid_content_length = true;
    }
  }

  /**
   * Send the response of a request.
   *
   * From a libcno callback on the I/O thread it is written at once. From
   * anywhere else, a request handler's thread above all, it is queued and
   * written by the I/O thread: only that thread may use libcno.
   */
  bool send(const uint32_t *stream_id_ptr, const int status_code,
            const std::string &method, const std::string &path,
            const Headers &headers, const http::base::IOBuffer &data) override {
    if (!stream_id_ptr) return false;  // a server answers, it doesn't ask

    const auto max_response_body_size =
        connection_handler_->max_response_body_size();
    if (body_size_exceeds_limit(max_response_body_size, data.length())) {
      connection_handler_->log_max_response_body_size_rejection(
          max_response_body_size, data.length());

      Headers error_headers;
      static const http::base::IOBuffer k_empty;
      error_headers.add("Connection", "close");
      error_headers.add("Content-Length", "0");
      return send_or_queue(
          *stream_id_ptr, base::status_code::InternalError,
          base::status_code::to_string(base::status_code::InternalError),
          error_headers, k_empty.get(), true);
    }

    (void)path;  // a response has none
    return send_or_queue(*stream_id_ptr, status_code, method, headers,
                         data.get(), false);
  }

 private:
  /**
   * A request, from its head to the end of its stream.
   *
   * It is the "connection" of its ServerRequest: what the request handler
   * sends goes through the link, which outlives the connection. A request
   * handler's thread shares it with the connection, so that the request
   * stays while the handler works on it.
   */
  struct SessionData final : public http::base::ConnectionInterface {
    SessionData(std::shared_ptr<ConnectionLink> connection_link,
                const uint32_t session_id, const base::method::key_type method,
                const std::string &path, http::base::Headers &&headers,
                uint64_t max_body_size)
        : link{std::move(connection_link)},
          request(this, session_id, method, path, std::move(headers)),
          max_request_body_size(max_body_size) {}

    bool send(const uint32_t *stream_id_ptr, const int status_code,
              const std::string &method, const std::string &path,
              const http::base::Headers &headers,
              const http::base::IOBuffer &data) override {
      replied = true;
      std::lock_guard<std::mutex> lock(link->mutex);
      if (!link->connection) return false;
      return link->connection->send(stream_id_ptr, status_code, method, path,
                                    headers, data);
    }

    std::string get_peer_address() const override { return link->peer_address; }
    uint16_t get_peer_port() const override { return link->peer_port; }
    void start() override {}
    void shutdown(bool) override {}

    uint32_t stream_id() { return request.get_data().stream_id_; }

    std::shared_ptr<ConnectionLink> link;
    ServerRequest request;
    uint64_t max_request_body_size;
    uint64_t input_body_size{0};
    bool payload_limit_exceeded{false};
    // the request went to its handler; of an HTTP/1 connection it is the one
    // the connection waits for
    bool dispatched{false};
    // HTTP/2: the end of the response body that the client's flow-control
    // window didn't take yet
    std::string unsent;
    size_t unsent_offset{0};
    // the stream ended or the connection is gone: nobody waits for the reply
    std::atomic<bool> cancelled{false};
    std::atomic<bool> replied{false};
  };

  struct Response {
    uint32_t stream_id;
    int status_code;
    std::string status_text;
    Headers headers;
    std::string body;
    bool close_connection;
  };

  bool is_http2() const { return CNO_HTTP2 == Parent::cno_.mode; }

  /**
   * What a callback returns after it answered a request it refuses: an
   * HTTP/1 connection closes, an HTTP/2 connection only lost a stream.
   */
  int refused() const { return is_http2() ? 0 : 1; }

  bool send_or_queue(const uint32_t stream_id, const int status_code,
                     const std::string &status_text, const Headers &headers,
                     const std::string &body, const bool close_connection) {
    if (Parent::on_io_thread() && Parent::in_consume_) {
      return write_response(stream_id, status_code, status_text, headers, body,
                            close_connection);
    }

    Response response{stream_id, status_code, status_text,
                      {},        body,        close_connection};
    for (const auto &header : headers) {
      response.headers.add(header.first, std::string{header.second});
    }
    {
      std::lock_guard<std::mutex> lock(responses_mutex_);
      responses_.push_back(std::move(response));
    }
    impl::post_to_io_thread(
        Parent::socket_,
        [link = link_]() {
          http::base::ConnectionInterface *connection;
          {
            std::lock_guard<std::mutex> lock(link->mutex);
            connection = link->connection;
          }
          // The connection goes on this thread only, so it is still there.
          if (connection) {
            static_cast<ServerConnection *>(connection)->write_responses();
          }
        },
        0);
    return true;
  }

  /**
   * Write the queued responses. May delete the connection.
   */
  void write_responses() {
    std::deque<Response> responses;
    {
      std::lock_guard<std::mutex> lock(responses_mutex_);
      responses.swap(responses_);
    }
    const bool waited = waits_for_handler_;
    for (const auto &response : responses) {
      write_response(response.stream_id, response.status_code,
                     response.status_text, response.headers, response.body,
                     response.close_connection);
    }

    if (waited && !waits_for_handler_) Parent::continue_input();
  }

  bool write_response(const uint32_t stream_id, const int status_code,
                      const std::string &status_text, const Headers &headers,
                      const std::string &body, const bool close_connection) {
    // Keep the request: the stream may end while its response is written.
    std::shared_ptr<SessionData> session;
    if (auto it = sessions_.find(stream_id); it != sessions_.end()) {
      session = it->second;
    }
    if (session && session->dispatched && !is_http2()) {
      // the next request of the connection may come
      waits_for_handler_ = false;
      Parent::resume();
    }
    if (close_connection && !is_http2()) Parent::keep_alive_ = false;

    static const std::string k_no_path;
    const bool only_header = body.empty();
    if (!Parent::write_head(stream_id, status_code, status_text, k_no_path,
                            headers, only_header)) {
      return false;
    }
    if (only_header) return true;

    const int written =
        cno_write_data(&this->cno_, stream_id, body.data(), body.size(), true);
    if (written < 0) return false;
    if (static_cast<size_t>(written) == body.size()) return true;

    // HTTP/2: the client takes the rest when it opens its window
    // (on_cno_flow_increase()).
    if (!session) {
      cno_write_reset(&this->cno_, stream_id, CNO_RST_INTERNAL_ERROR);
      return false;
    }
    session->unsent.assign(body, written, std::string::npos);
    session->unsent_offset = 0;
    return true;
  }

  void write_unsent(const std::shared_ptr<SessionData> &session) {
    if (session->unsent.empty()) return;

    const auto size = session->unsent.size() - session->unsent_offset;
    const int written = cno_write_data(
        &this->cno_, session->stream_id(),
        session->unsent.data() + session->unsent_offset, size, true);
    if (written < 0 || static_cast<size_t>(written) == size) {
      session->unsent.clear();
      session->unsent_offset = 0;
      return;
    }
    session->unsent_offset += written;
  }

  int on_cno_flow_increase(const uint32_t id) override {
    if (id != 0) {
      if (auto it = sessions_.find(id); it != sessions_.end()) {
        const auto session = it->second;
        write_unsent(session);
      }
      return 0;
    }

    // Writing the end of a response ends its stream and takes it out of
    // sessions_.
    std::vector<std::shared_ptr<SessionData>> waiting;
    for (const auto &entry : sessions_) {
      if (!entry.second->unsent.empty()) waiting.push_back(entry.second);
    }
    for (const auto &session : waiting) write_unsent(session);
    return 0;
  }

  enum class Protocol { kHttp1, kHttp2, kUnknown, kInvalid };

  Protocol choose_protocol() {
    using namespace std::literals;
    static constexpr auto k_preface = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"sv;

    const bool http2_enabled = connection_handler_->http2_enabled();
    const auto alpn = impl::negotiated_protocol(this->socket_);
    // Over TLS a client that wants HTTP/2 has to say so in the handshake.
    if (alpn && (!http2_enabled || *alpn != "h2")) return Protocol::kHttp1;
    if (!alpn && !http2_enabled) return Protocol::kHttp1;

    const auto size = std::min(early_input_.size(), k_preface.size());
    if (early_input_.compare(0, size, k_preface, 0, size) != 0) {
      return alpn ? Protocol::kInvalid : Protocol::kHttp1;
    }
    return size < k_preface.size() ? Protocol::kUnknown : Protocol::kHttp2;
  }

  /**
   * The first bytes of a connection say which HTTP version it is; libcno
   * gets them once that is known.
   */
  int consume(const char *data, size_t size) override {
    if (protocol_chosen_) return cno_consume(&this->cno_, data, size);

    if (size != 0) early_input_.append(data, size);
    const auto protocol = choose_protocol();
    if (protocol == Protocol::kUnknown) return CNO_OK;
    if (protocol == Protocol::kInvalid) {
      return CNO_ERROR(PROTOCOL, "HTTP/2 was negotiated, but not spoken");
    }
    protocol_chosen_ = true;

    const bool http2 = protocol == Protocol::kHttp2;
    auto settings = this->cno_.settings[CNO_LOCAL];
    // An HTTP/1 connection handles one request at a time: libcno stops at
    // the next one until the response is written.
    settings.max_concurrent_streams =
        http2 ? connection_handler_->http2_max_concurrent_streams() : 1;
    if (cno_configure(&this->cno_, &settings) < 0) return -1;
    // libcno goes over to HTTP/2 itself when it finds the preface.
    this->cno_.disallow_h2_prior_knowledge = http2 ? 0 : 1;
    if (cno_begin(&this->cno_, CNO_HTTP1) < 0) return -1;

    std::string input;
    input.swap(early_input_);
    return cno_consume(&this->cno_, input.data(), input.size());
  }

  int on_settings() override {
    // Server doesn't need to synchronize to settings, it receives settings as
    // part of the request.
    return 0;
  }

  int on_cno_message_body(const uint32_t session_id, const char *data,
                          const size_t size) override {
    // The 'cno' executes callbacks in following order:
    //
    // * on_cno_message_head
    // * on_cno_message_body
    // * on_cno_message_tail
    // * on_cno_stream_end
    //
    // A request that on_cno_message_head refused has no session; of an
    // HTTP/2 connection the rest of it still arrives.
    auto it = sessions_.find(session_id);
    if (it == sessions_.end()) {
      return refused();
    }
    const auto session = it->second;
    if (session->payload_limit_exceeded) {
      return refused();
    }

    if (body_size_exceeds_limit(session->max_request_body_size,
                                session->input_body_size, size)) {
      connection_handler_->log_max_request_body_size_rejection(
          session->max_request_body_size, std::nullopt);
      session->payload_limit_exceeded = true;
      if (!is_http2()) Parent::keep_alive_ = false;
      session->request.send_reply(base::status_code::PayloadTooLarge);
      return refused();
    }

    session->input_body_size += size;
    session->request.get_data().input_body_.get().append(data, size);
    return 0;
  }

  int on_cno_message_tail(const uint32_t session_id,
                          [[maybe_unused]] const cno_tail_t *tail) override {
    auto it = sessions_.find(session_id);
    if (it == sessions_.end() || it->second->payload_limit_exceeded) {
      return refused();
    }

    if (request_handler_) {
      // a copy: the stream may end, and leave sessions_, while it is handled
      const auto session = it->second;
      dispatch(session);
    }

    return 0;
  }

  /**
   * Hand a complete request to its handler.
   */
  void dispatch(const std::shared_ptr<SessionData> &session) {
    session->dispatched = true;
    if (!is_http2()) {
      // Nothing more is read until the response is written.
      waits_for_handler_ = true;
      Parent::suspend();
    }

    auto *executor = connection_handler_->request_executor();
    if (!executor) {
      // An exception ends the connection (cno/callback_init.cc).
      run_request(session, request_handler_);
      return;
    }

    ++session->link->requests_in_flight;
    executor->execute([session, handler = request_handler_]() {
      try {
        run_request(session, handler);
      } catch (...) {
        if (!session->replied) {
          try {
            session->request.send_error(base::status_code::InternalError);
          } catch (...) {
          }
        }
      }
      --session->link->requests_in_flight;
    });
  }

  static void run_request(const std::shared_ptr<SessionData> &session,
                          RequestHandlerInterface *handler) {
    if (session->cancelled) return;

    handler->route(session->request);
    // Without a response an HTTP/1 connection would wait for ever.
    if (!session->replied) {
      session->request.send_error(base::status_code::InternalError);
    }
  }

  int on_cno_stream_end(const uint32_t id) override {
    if (auto it = sessions_.find(id); it != sessions_.end()) {
      it->second->cancelled = true;
      sessions_.erase(it);
    }
    return 0;
  }

  int on_cno_message_head(const uint32_t session_id,
                          const cno_message_t *msg) override {
    if (!first_request_) http_connections_reused++;
    first_request_ = false;
    const auto method_pos =
        base::method::from_string_to_post(cno::to_string(msg->method));
    // restd: a method the server doesn't know is Unknown, which as a position
    // is out of range for the shift and for the allowed-methods bitset
    // (undefined behaviour); such a request gets 501 like a method that isn't
    // allowed.
    const bool known_method = method_pos <= base::method::Pos::kLast;
    const auto method_key =
        known_method ? static_cast<base::method::key_type>(1 << method_pos)
                     : base::method::key_type{0};

    http::base::Headers input_headers;
    const auto path = cno::to_string(msg->path);
    cno::Sequence<const cno_header_t> sequence{msg->headers, msg->headers_len};

    BodyHeadersValidationResult body_headers{};
    // libcno may normalize HTTP/1 request framing headers before exposing the
    // header list, so use parser-provided presence flags for conflict checks.
    body_headers.has_transfer_encoding = msg->has_transfer_encoding != 0;
    body_headers.has_content_length = msg->has_content_length != 0;
    std::string authority;
    for (const auto &header : sequence) {
      auto header_name = cno::to_string(header.name);
      auto header_value = cno::to_string(header.value);
      // HTTP/2: what libcno leaves of the pseudo-headers. ":authority" is
      // the Host header of the request; ":scheme" says nothing new.
      if (!header_name.empty() && header_name[0] == ':') {
        if (header_name == ":authority") authority = std::move(header_value);
        continue;
      }
      update_body_related_header(header_name, header_value, body_headers);
      input_headers.add(std::move(header_name), std::move(header_value));
    }
    if (!authority.empty() && !input_headers.find("Host")) {
      input_headers.add("Host", std::move(authority));
    }
    // restd: the rejections below reply without the request's URI, as the
    // one for a method that isn't allowed does: they don't need it, and
    // parsing the path can throw (mysqlrouter::URIError, e.g. for "/%zz").
    if (body_headers.has_transfer_encoding && body_headers.has_content_length) {
      connection_handler_->log_invalid_request_body_headers_rejection(
          "both Content-Length and Transfer-Encoding are present");
      if (!is_http2()) Parent::keep_alive_ = false;
      ServerRequest(this, session_id, method_key, "", std::move(input_headers))
          .send_reply(base::status_code::BadRequest);
      return refused();
    }

    if (body_headers.invalid_content_length) {
      connection_handler_->log_invalid_request_body_headers_rejection(
          "invalid Content-Length");
      if (!is_http2()) Parent::keep_alive_ = false;
      ServerRequest(this, session_id, method_key, "", std::move(input_headers))
          .send_reply(base::status_code::BadRequest);
      return refused();
    }

    const auto max_request_body_size =
        connection_handler_->max_request_body_size();
    if (body_headers.content_length.has_value() &&
        *body_headers.content_length > max_request_body_size) {
      connection_handler_->log_max_request_body_size_rejection(
          max_request_body_size, body_headers.content_length);
      if (!is_http2()) Parent::keep_alive_ = false;
      ServerRequest(this, session_id, method_key, "", std::move(input_headers))
          .send_reply(base::status_code::PayloadTooLarge);
      return refused();
    }

    if (!known_method || !(*Parent::allowed_method_)[method_pos]) {
      ServerRequest(this, session_id, method_key, "", std::move(input_headers))
          .send_error(base::status_code::NotImplemented);
      return refused();
    }

    // HTTP/2: a client can end a stream and open the next one faster than
    // the handlers finish. The requests it left behind still count.
    if (link_->requests_in_flight.load() >=
        connection_handler_->http2_max_concurrent_streams()) {
      ServerRequest(this, session_id, method_key, "", std::move(input_headers))
          .send_error(base::status_code::ServiceUnavailable);
      return refused();
    }

    sessions_.erase(session_id);
    try {
      auto session = std::make_shared<SessionData>(
          link_, session_id, method_key, path, std::move(input_headers),
          max_request_body_size);

      char buffer[90];
      http::base::time_to_rfc5322_fixdate(time(nullptr), buffer,
                                          sizeof(buffer));
      session->request.get_output_headers().add("Date", buffer);
      session->request.get_output_headers().add(
          "Content-Type", "text/html; charset=ISO-8859-1");
      sessions_.emplace(session_id, std::move(session));
    } catch (...) {
      ServerRequest(this, session_id, method_key, "", http::base::Headers{})
          .send_error(base::status_code::BadRequest);
      return refused();
    }

    return 0;
  }

  bool first_request_{true};
  bool protocol_chosen_{false};
  // HTTP/1: a request is with its handler and nothing is read
  bool waits_for_handler_{false};
  // what the client sent before the HTTP version was known
  std::string early_input_;
  std::shared_ptr<ConnectionLink> link_{std::make_shared<ConnectionLink>()};
  std::map<SessionId, std::shared_ptr<SessionData>> sessions_;
  std::mutex responses_mutex_;
  std::deque<Response> responses_;
  RequestHandlerInterface *request_handler_;
  ConnectionStatusCallbacks *connection_handler_;
};

}  // namespace server
}  // namespace http

#endif  // ROUTER_SRC_HTTP_SRC_HTTP_SERVER_CONNECTION_H_
