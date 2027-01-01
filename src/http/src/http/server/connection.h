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
// The request bodies one HTTP/2 connection may have in memory at a time, in
// units of the limit for one request body. Each stream has a body of its
// own, and without it a connection could hold as many as it has streams.
// The same goes for the response bodies its client has not taken yet, in
// units of the limit for one response body.
constexpr uint64_t kHttp2BodyBudgetFactor{4};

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
void post_to_io_thread(Socket &socket, F &&f) {
  if constexpr (requires { socket.post(std::forward<F>(f)); }) {
    socket.post(std::forward<F>(f));
  } else {
    net::post(http::base::impl::get_socket(&socket)->get_executor(),
              std::forward<F>(f));
  }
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
  // requests that went to a handler's thread and are not answered yet
  std::atomic<uint32_t> requests_in_flight{0};
  // the request bodies of the requests that still exist, in bytes
  std::atomic<uint64_t> request_body_bytes{0};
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

  /**
   * Stop the connection. An HTTP/1 connection closes after the response it
   * owes. An HTTP/2 connection tells the client that no new request is
   * taken (GOAWAY) and closes when the requests that are with their
   * handlers are answered. A request that isn't complete yet is refused: its
   * client knows that it was not carried out and may send it again. Only as
   * many are refused as libcno remembers (what the client sent for a stream
   * that libcno forgot would end the connection); the others may finish.
   *
   * The server stops its connections more than once; a later call changes
   * nothing.
   */
  void stop() override {
    if (!is_http2()) {
      Parent::stop();
      return;
    }
    if (draining_) return;
    draining_ = true;

    std::vector<SessionId> incomplete;
    for (const auto &entry : sessions_) {
      if (incomplete.size() == CNO_STREAM_RESET_HISTORY) break;
      if (!entry.second->dispatched) incomplete.push_back(entry.first);
    }
    for (const auto id : incomplete) {
      cno_write_reset(&this->cno_, id, CNO_RST_REFUSED_STREAM);
    }
    cno_shutdown(&this->cno_);
    close_if_drained();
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
   * Write the response of a request. Only for the connection's I/O thread:
   * a libcno callback that answers a request itself. A request handler goes
   * through its request (SessionData::send()), which queues the response
   * when it runs on another thread.
   */
  bool send(const uint32_t *stream_id_ptr, const int status_code,
            const std::string &method, const std::string &path,
            const Headers &headers, const http::base::IOBuffer &data) override {
    if (!stream_id_ptr) return false;  // a server answers, it doesn't ask

    if (response_too_large(data.length())) {
      return write_response(Response::too_large(*stream_id_ptr));
    }

    (void)path;  // a response has none
    return write_response(*stream_id_ptr, status_code, method, headers,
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

    ~SessionData() override { link->request_body_bytes -= input_body_size; }

    bool send(const uint32_t *stream_id_ptr, const int status_code,
              const std::string &method, const std::string &path,
              const http::base::Headers &headers,
              const http::base::IOBuffer &data) override {
      replied = true;
      // The client can only send its next request after this answer, so the
      // request stops counting now and not when the handler has returned.
      leave_flight();
      if (!stream_id_ptr) return false;

      // The connection stays as long as the link is locked.
      const auto connection = [this]() {
        return static_cast<ServerConnection *>(link->connection);
      };
      bool too_large;
      {
        std::lock_guard<std::mutex> lock(link->mutex);
        if (!connection()) return false;
        if (connection()->consuming_here()) {
          return connection()->send(stream_id_ptr, status_code, method, path,
                                    headers, data);
        }
        too_large = connection()->response_too_large(data.length());
      }

      // From a request handler's thread: only the I/O thread may use libcno,
      // so it gets a copy to write. The copy is made without the lock.
      auto response = too_large
                          ? Response::too_large(*stream_id_ptr)
                          : Response{*stream_id_ptr, status_code, method, {},
                                     data.get(),     false};
      if (!too_large) {
        for (const auto &header : headers) {
          response.headers.add(header.first, std::string{header.second});
        }
      }

      std::lock_guard<std::mutex> lock(link->mutex);
      if (!connection()) return false;
      connection()->queue_response(std::move(response));
      return true;
    }

    std::string get_peer_address() const override { return link->peer_address; }
    uint16_t get_peer_port() const override { return link->peer_port; }
    void start() override {}
    void shutdown(bool) override {}

    uint32_t stream_id() { return request.get_data().stream_id_; }
    size_t unsent_size() const { return unsent.size() - unsent_offset; }

    void enter_flight() {
      in_flight = true;
      ++link->requests_in_flight;
    }
    // at the answer, or when the handler is done without one
    void leave_flight() {
      if (in_flight.exchange(false)) --link->requests_in_flight;
    }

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
    // counted in the link's requests_in_flight
    std::atomic<bool> in_flight{false};
  };

  struct Response {
    uint32_t stream_id;
    int status_code;
    std::string status_text;
    Headers headers;
    std::string body;
    bool close_connection;

    static Response without_body(const uint32_t stream_id,
                                 const int status_code, const bool close) {
      Response response{
          stream_id, status_code, base::status_code::to_string(status_code),
          {},        {},          close};
      if (close) response.headers.add("Connection", "close");
      response.headers.add("Content-Length", "0");
      return response;
    }

    // what the client gets in place of a response that is over the limit
    static Response too_large(const uint32_t stream_id) {
      return without_body(stream_id, base::status_code::InternalError, true);
    }
  };

  /**
   * @param limit  for the response and what is `kept` for the client already
   */
  bool response_too_large(const uint64_t limit, const uint64_t kept,
                          const size_t size) {
    if (!body_size_exceeds_limit(limit, kept, size)) return false;

    connection_handler_->log_max_response_body_size_rejection(limit,
                                                              kept + size);
    return true;
  }

  bool response_too_large(const size_t size) {
    return response_too_large(connection_handler_->max_response_body_size(), 0,
                              size);
  }

  /**
   * HTTP/2: every stream has a response of its own, and a client that
   * doesn't read would otherwise have them all kept for it.
   */
  uint64_t response_budget() const {
    return kHttp2BodyBudgetFactor *
           connection_handler_->max_response_body_size();
  }
  // what is written and not sent, and what waits for the client's window
  uint64_t responses_kept() const {
    return Parent::pending_output_size() + unsent_bytes_;
  }

  bool write_response(const Response &response) {
    return write_response(response.stream_id, response.status_code,
                          response.status_text, response.headers, response.body,
                          response.close_connection);
  }

  bool is_http2() const { return CNO_HTTP2 == Parent::cno_.mode; }

  /**
   * After stop(): close once no stream is open any more. What is written
   * and not sent yet still goes out.
   */
  void close_if_drained() {
    if (draining_ && sessions_.empty()) Parent::stop();
  }

  /**
   * What a callback returns after it answered a request it refuses: an
   * HTTP/1 connection closes, an HTTP/2 connection only lost a stream.
   */
  int refused() const { return is_http2() ? 0 : 1; }

  /**
   * Leave a response to the I/O thread. The caller holds the link's lock.
   */
  void queue_response(Response &&response) {
    bool first;
    {
      std::lock_guard<std::mutex> lock(responses_mutex_);
      first = responses_.empty();
      responses_.push_back(std::move(response));
    }
    // Responses that wait already have their write_responses() under way.
    if (!first) return;

    impl::post_to_io_thread(Parent::socket_, [link = link_]() {
      http::base::ConnectionInterface *connection;
      {
        std::lock_guard<std::mutex> lock(link->mutex);
        connection = link->connection;
      }
      // The connection goes on this thread only, so it is still there.
      if (connection) {
        static_cast<ServerConnection *>(connection)->write_responses();
      }
    });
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
    // HTTP/1: nothing is read while a request is with its handler.
    const bool waited = Parent::suspend_;
    for (auto &response : responses) {
      write_response(response.stream_id, response.status_code,
                     response.status_text, response.headers, response.body,
                     response.close_connection, &response.body);
    }

    if (waited && !Parent::suspend_) Parent::continue_input();
  }

  /**
   * @param owned_body  `body` again if the caller has no more use for it:
   *                    what the client doesn't take yet is then kept
   *                    without a copy
   */
  bool write_response(const uint32_t stream_id, const int status_code,
                      const std::string &status_text, const Headers &headers,
                      const std::string &body, const bool close_connection,
                      std::string *owned_body = nullptr) {
    // Keep the request: the stream may end while its response is written.
    std::shared_ptr<SessionData> session;
    if (auto it = sessions_.find(stream_id); it != sessions_.end()) {
      session = it->second;
    }
    if (session && session->dispatched && !is_http2()) {
      // the next request of the connection may come
      Parent::resume();
    }
    if (close_connection && !is_http2()) Parent::keep_alive_ = false;

    static const std::string k_no_path;
    if (is_http2() && !body.empty() &&
        response_too_large(response_budget(), responses_kept(), body.size())) {
      // without a body, so this is not asked again
      return write_response(Response::without_body(
          stream_id, base::status_code::ServiceUnavailable, false));
    }
    const bool only_header = body.empty();
    if (!Parent::write_head(stream_id, status_code, status_text, k_no_path,
                            headers, only_header)) {
      return write_failed(stream_id);
    }
    if (only_header) return true;

    const int written =
        cno_write_data(&this->cno_, stream_id, body.data(), body.size(), true);
    if (written < 0) return write_failed(stream_id);
    if (static_cast<size_t>(written) == body.size()) return true;

    // HTTP/2: the client takes the rest when it opens its window
    // (on_cno_flow_increase()).
    if (!session || session->cancelled || !session->unsent.empty()) {
      cno_write_reset(&this->cno_, stream_id, CNO_RST_INTERNAL_ERROR);
      return false;
    }
    if (owned_body) {
      session->unsent = std::move(*owned_body);
      session->unsent_offset = written;
    } else {
      session->unsent.assign(body, written, std::string::npos);
      session->unsent_offset = 0;
    }
    unsent_bytes_ += session->unsent_size();
    return true;
  }

  /**
   * A response, or the rest of one, could not be written (a header value
   * libcno refuses, for example). An HTTP/2 client would wait for it as long
   * as the connection lasts, with the stream counting against its limit: end
   * the stream. Nothing happens if the stream is gone already.
   */
  bool write_failed(const uint32_t stream_id) {
    if (is_http2()) {
      cno_write_reset(&this->cno_, stream_id, CNO_RST_INTERNAL_ERROR);
    }
    return false;
  }

  void write_unsent(const std::shared_ptr<SessionData> &session) {
    if (session->unsent.empty()) return;

    // Taken out while it is written: the write may end the stream.
    std::string body;
    unsent_bytes_ -= session->unsent_size();
    body.swap(session->unsent);
    // with nothing in `unsent` there is no offset into it: the write may end
    // the stream, which takes what is unsent out of unsent_bytes_
    const auto offset = std::exchange(session->unsent_offset, 0);
    const auto size = body.size() - offset;
    const int written = cno_write_data(&this->cno_, session->stream_id(),
                                       body.data() + offset, size, true);
    if (written < 0) {
      write_failed(session->stream_id());
      return;
    }
    if (static_cast<size_t>(written) == size || session->cancelled) return;
    session->unsent.swap(body);
    session->unsent_offset = offset + written;
    unsent_bytes_ += session->unsent_size();
  }

  int on_cno_flow_increase(const uint32_t id) override {
    if (id != 0) {
      if (auto it = sessions_.find(id); it != sessions_.end()) {
        const auto session = it->second;
        write_unsent(session);
      }
      return 0;
    }

    if (unsent_bytes_ == 0) return 0;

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
    if (!http2_enabled || (alpn && *alpn != "h2")) return Protocol::kHttp1;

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
    if (it == sessions_.end() || it->second->payload_limit_exceeded) {
      return refused();
    }
    const auto session = it->second;

    if (body_size_exceeds_limit(session->max_request_body_size,
                                session->input_body_size, size)) {
      connection_handler_->log_max_request_body_size_rejection(
          session->max_request_body_size, std::nullopt);
      session->payload_limit_exceeded = true;
      session->request.send_reply(base::status_code::PayloadTooLarge);
      return refused();
    }

    // HTTP/2: all the streams of the connection together
    if (is_http2() &&
        body_size_exceeds_limit(
            kHttp2BodyBudgetFactor * session->max_request_body_size,
            link_->request_body_bytes.load(), size)) {
      session->payload_limit_exceeded = true;
      session->request.send_error(base::status_code::ServiceUnavailable);
      return refused();
    }

    link_->request_body_bytes += size;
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
      Parent::suspend();
    }

    auto *executor = connection_handler_->request_executor();
    // On this thread: all of the request if there are no request threads,
    // else what of it can't take long.
    const auto handle_here = [&]() {
      if (executor) return request_handler_->route_or_defer(session->request);
      request_handler_->route(session->request);
      return Deferred{};
    };
    // Without request threads an HTTP/1 handler's exception ends the
    // connection (cno/callback_init.cc), as upstream. With them it is
    // answered 500, also when the part that runs here throws.
    auto deferred = is_http2() || executor
                        ? run_request_or_fail(session, handle_here)
                        : run_request(session, handle_here);
    if (!deferred) return;

    session->enter_flight();
    const bool accepted =
        executor->execute([session, deferred = std::move(deferred)]() {
          run_request_or_fail(session, [&]() {
            deferred(session->request);
            return Deferred{};
          });
          session->leave_flight();
        });
    if (!accepted) {
      // The server is going down; without an answer an HTTP/1 connection
      // would wait for one.
      session->leave_flight();
      session->request.send_error(base::status_code::ServiceUnavailable);
    }
  }

  /**
   * Answer a request that isn't taken, without its URI: the answer doesn't
   * need it, and parsing the path can throw (mysqlrouter::URIError, e.g. for
   * "/%zz").
   */
  int reject(const uint32_t session_id, const base::method::key_type method,
             http::base::Headers &&headers, const int status_code,
             const bool error_page = false) {
    ServerRequest request(this, session_id, method, "", std::move(headers));
    if (error_page) {
      request.send_error(status_code);
    } else {
      request.send_reply(status_code);
    }
    return refused();
  }

  using Deferred = RequestHandlerInterface::Deferred;

  /**
   * @param handle  handles the request, or returns what does
   * @returns what `handle` left to do; empty if the request is handled
   */
  template <typename Handle>
  static Deferred run_request(const std::shared_ptr<SessionData> &session,
                              const Handle &handle) {
    if (session->cancelled) return {};

    auto deferred = handle();
    // Without a response an HTTP/1 connection would wait for ever.
    if (!deferred && !session->replied) {
      session->request.send_error(base::status_code::InternalError);
    }
    return deferred;
  }

  /**
   * run_request(), with a handler's exception as the answer 500 of its
   * request: the other requests of the connection have nothing to do with
   * it.
   */
  template <typename Handle>
  static Deferred run_request_or_fail(
      const std::shared_ptr<SessionData> &session, const Handle &handle) {
    try {
      return run_request(session, handle);
    } catch (...) {
      if (session->replied) return {};
      try {
        session->request.send_error(base::status_code::InternalError);
      } catch (...) {
      }
    }
    return {};
  }

  int on_cno_stream_end(const uint32_t id) override {
    if (auto it = sessions_.find(id); it != sessions_.end()) {
      it->second->cancelled = true;
      unsent_bytes_ -= it->second->unsent_size();
      sessions_.erase(it);
      close_if_drained();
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
    // The request's host is the header ":authority" for both HTTP versions:
    // libcno hands on the Host header of an HTTP/1 request under that name.
    for (const auto &header : sequence) {
      auto header_name = cno::to_string(header.name);
      auto header_value = cno::to_string(header.value);
      update_body_related_header(header_name, header_value, body_headers);
      input_headers.add(std::move(header_name), std::move(header_value));
    }
    if (body_headers.has_transfer_encoding && body_headers.has_content_length) {
      connection_handler_->log_invalid_request_body_headers_rejection(
          "both Content-Length and Transfer-Encoding are present");
      return reject(session_id, method_key, std::move(input_headers),
                    base::status_code::BadRequest);
    }

    if (body_headers.invalid_content_length) {
      connection_handler_->log_invalid_request_body_headers_rejection(
          "invalid Content-Length");
      return reject(session_id, method_key, std::move(input_headers),
                    base::status_code::BadRequest);
    }

    const auto max_request_body_size =
        connection_handler_->max_request_body_size();
    if (body_headers.content_length.has_value() &&
        *body_headers.content_length > max_request_body_size) {
      connection_handler_->log_max_request_body_size_rejection(
          max_request_body_size, body_headers.content_length);
      return reject(session_id, method_key, std::move(input_headers),
                    base::status_code::PayloadTooLarge);
    }

    if (!known_method || !(*Parent::allowed_method_)[method_pos]) {
      return reject(session_id, method_key, std::move(input_headers),
                    base::status_code::NotImplemented, true);
    }

    // HTTP/2: a client can end a stream and open the next one faster than
    // the handlers finish. The requests it left behind still count.
    // Nor is a request run for a client that has not taken what it has got:
    // its answer could only be 503 (write_response()).
    if (link_->requests_in_flight.load() >=
            connection_handler_->http2_max_concurrent_streams() ||
        (is_http2() && responses_kept() >= response_budget())) {
      return reject(session_id, method_key, std::move(input_headers),
                    base::status_code::ServiceUnavailable, true);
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
      return reject(session_id, method_key, http::base::Headers{},
                    base::status_code::BadRequest, true);
    }

    return 0;
  }

  bool first_request_{true};
  bool protocol_chosen_{false};
  // HTTP/2: what the requests have in `unsent` together, in bytes
  size_t unsent_bytes_{0};
  // HTTP/2: stop() was called, the connection closes with its last stream
  bool draining_{false};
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
