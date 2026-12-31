/*
  Copyright (c) 2023, 2026, Oracle and/or its affiliates.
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

#ifndef ROUTER_SRC_MYSQL_REST_SERVICE_SRC_COLLECTOR_MYSQL_SQL_SESSION_H_
#define ROUTER_SRC_MYSQL_REST_SERVICE_SRC_COLLECTOR_MYSQL_SQL_SESSION_H_

#include "mysql/harness/destination.h"
#include "mysqlrouter/mysql_session.h"

#include <vector>

#include "secure_string.h"  // NOLINT(build/include_subdir)

namespace collector {

class DestinationProvider;

/**
 * Whether the error of a statement or connect puts the node in doubt, not
 * the statement: the connection failed or was lost, or a Galera node is
 * outside the primary component (1047, and 1180 at COMMIT).
 */
bool is_node_failure(unsigned int code);

/// On a Galera node: a read waits until the node has applied what the
/// cluster committed before the statement.
inline constexpr char kSetGaleraSyncWait[] = "SET SESSION wsrep_sync_wait = 1";

/**
 * A read-only server refused a write (ER_OPTION_PREVENTS_STATEMENT), on a
 * connection whose provider follows a failover, and no statement had changed
 * rows on the connection since it was taken from its pool: the request left
 * nothing behind, whatever the tables' engine, and the writes go to another
 * server now or in a moment. The same error for everybody who doesn't ask.
 */
class WriteRefused : public mysqlrouter::MySQLSession::Error {
 public:
  explicit WriteRefused(const Error &e) : Error(e) {}
};

class CountedMySQLSession : public mysqlrouter::MySQLSession {
 public:
  using Sqls = std::vector<std::string>;
  struct ConnectionParameters {
    struct SslOptions {
      mysql_ssl_mode ssl_mode;
      std::string tls_version;
      std::string ssl_cipher;
      std::string ca;
      std::string capath;
      std::string crl;
      std::string crlpath;
    } ssl_opts;
    struct SslCert {
      std::string cert;
      std::string key;
    } ssl_cert;
    struct ConnOptions {
      mysql_harness::Destination destination{mysql_harness::TcpDestination{}};

      std::string username;
      mysql_harness::SecureString password;
      std::string default_schema;
      int connect_timeout{kDefaultConnectTimeout};
      int read_timeout{kDefaultReadTimeout};
      unsigned long extra_client_flags{0};
    } conn_opts;
  };

  CountedMySQLSession();
  ~CountedMySQLSession() override;

  virtual void allow_failure_at_next_query();
  virtual ConnectionParameters get_connection_parameters() const;
  virtual void execute_initial_sqls();
  virtual Sqls get_initial_sqls() const;
  virtual void connect_and_set_opts(
      const ConnectionParameters &connection_params, const Sqls &initial_sqls);
  // restd: track the GTIDs of the connection's own transactions (initial SQL
  // after every (re)connect). Upstream's MySQL mechanism, parked: the SET is
  // skipped on MariaDB (GTID read-your-writes is Milestone 4, see PLAN.md).
  void set_track_own_gtids(bool track) { track_own_gtids_ = track; }
  /**
   * The provider the connection's node came from; it must outlive the
   * session. It is told about node failures, and a reconnect goes to the
   * node it names then.
   */
  void set_destination_provider(DestinationProvider *provider) {
    provider_ = provider;
  }
  /// Whether the provider still gives out the connection's node.
  bool on_supported_node() const;
  /// Whether a pool can hand the connection out again as it is: connected,
  /// nothing unread on it, no client error left by its last statement.
  /// Whether its node is still one to use is the pool's to say: its provider
  /// need not be the connection's.
  bool is_reusable();
  /// Replaces the statements that run after every (re)connect.
  void set_initial_sqls(const Sqls &sqls) { initial_sqls_ = sqls; }
  /**
   * Connects again with the session's parameters and initial statements: to
   * the same node while its provider still gives it out, else to the node
   * the provider names now. Throws NoDestinationError, Error.
   */
  void reconnect();
  // restd: the server's sql_mode without NO_BACKSLASH_ESCAPES, which the
  // quoting of values needs; run on every connect, reset and change of user
  void enable_backslash_escapes();
  virtual void connect(const ConnectionParameters &connection_params);

  void connect(const MySQLSession &other, const std::string &username,
               const mysql_harness::SecureString &password) override;
  void connect(const std::string &host, unsigned int port,
               const std::string &username,
               const mysql_harness::SecureString &password,
               const std::string &unix_socket,
               const std::string &default_schema,
               int connect_timeout = kDefaultConnectTimeout,
               int read_timeout = kDefaultReadTimeout,
               unsigned long extra_client_flags = 0) override;

  void change_user(const std::string &user,
                   const mysql_harness::SecureString &password,
                   const std::string &db) override;
  void reset() override;
  uint64_t prepare(const std::string &query) override;
  void prepare_execute_with_bind_parameters(
      uint64_t ps_id, std::vector<MYSQL_BIND> bind_parameters,
      const ResultRowProcessor &processor, const FieldValidator &validator,
      const OnResultSetEnd &on_resultset_end) override;
  void prepare_remove(uint64_t ps_id) override;

  void execute(
      const std::string &query) override;  // throws Error, std::logic_error

  void query(const std::string &query, const ResultRowProcessor &processor,
             const FieldValidator &validator)
      override;  // throws Error, std::logic_error
  std::unique_ptr<MySQLSession::ResultRow> query_one(
      const std::string &query,
      const FieldValidator &validator) override;  // throws Error
  std::unique_ptr<MySQLSession::ResultRow> query_one(
      const std::string &query) override;  // throws Error

 private:
  /// After a failed statement: reports the node and reconnects if the
  /// statement may run again; whether it did.
  bool reconnected_after(const Error &e);
  void report_node_failure(const Error &e, const ConnectionParameters &params);

  /// Throws WriteRefused in place of `e` when it is one.
  void throw_if_write_refused(const Error &e) const;

  DestinationProvider *provider_{nullptr};
  ConnectionParameters connection_params_;
  bool reconnect_at_next_query_{false};
  /// a statement changed rows since the connection was taken from its pool
  bool changed_rows_{false};
  Sqls initial_sqls_;
  bool track_own_gtids_{false};
};

}  // namespace collector

#endif  // ROUTER_SRC_MYSQL_REST_SERVICE_SRC_COLLECTOR_MYSQL_SQL_SESSION_H_
