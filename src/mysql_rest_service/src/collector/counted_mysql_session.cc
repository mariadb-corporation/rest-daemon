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

#include "collector/counted_mysql_session.h"

#include "collector/destination_provider.h"
#include "mrs/router_observation_entities.h"
#include "mrsd/compat_client.h"  // restd: CR_*, ER_*
#include "mysql/harness/destination.h"

namespace collector {

// restd: the server's sql_mode without NO_BACKSLASH_ESCAPES. Values are
// written into the SQL text with backslash escapes (escape_sql_string(),
// sqlstring), which the server reads only with backslash escapes on. Every
// connection runs it, also after a reset or a change of user (both restore
// the global sql_mode). The statement has no backslash: it parses in either
// mode.
static const char kSetSqlModeWithBackslashEscapes[] =
    "SET @@SESSION.sql_mode = TRIM(BOTH ',' FROM REPLACE(CONCAT(',', "
    "@@GLOBAL.sql_mode, ','), ',NO_BACKSLASH_ESCAPES,', ','))";

bool is_node_failure(unsigned int code) {
  switch (code) {
    case CR_CONNECTION_ERROR:
    case CR_CONN_HOST_ERROR:
    case CR_UNKNOWN_HOST:
    case CR_SERVER_GONE_ERROR:
    case CR_SERVER_LOST:
    case CR_SERVER_LOST_EXTENDED:
    case CR_SSL_CONNECTION_ERROR:
    case ER_UNKNOWN_COM_ERROR:    // WSREP has not yet prepared node
    case ER_ERROR_DURING_COMMIT:  // the node left the cluster at COMMIT
      return true;
    default:
      return false;
  }
}

class GuardBoolSetFalse {
 public:
  GuardBoolSetFalse(bool &value) : value_{value} {}
  ~GuardBoolSetFalse() { value_ = false; }

  bool &value_;
};

// X is a call expression, used as a statement.
// NOLINTBEGIN(bugprone-macro-parentheses)
#define CHECK_DISCONNECTION_RETURN(X)                  \
  {                                                    \
    GuardBoolSetFalse guard{reconnect_at_next_query_}; \
    try {                                              \
      return X;                                        \
    } catch (const CountedMySQLSession::Error &e) {    \
      if (reconnected_after(e)) return X;              \
      throw_if_write_refused(e);                       \
      throw;                                           \
    }                                                  \
  }

#define CHECK_DISCONNECTION_VOID(X)                    \
  {                                                    \
    GuardBoolSetFalse guard{reconnect_at_next_query_}; \
    try {                                              \
      X;                                               \
    } catch (const CountedMySQLSession::Error &e) {    \
      if (!reconnected_after(e)) {                     \
        throw_if_write_refused(e);                     \
        throw;                                         \
      }                                                \
      X;                                               \
      return; /* restd: the retry succeeded */         \
    }                                                  \
  }
// NOLINTEND(bugprone-macro-parentheses)

using MySQLSession = mysqlrouter::MySQLSession;

CountedMySQLSession::CountedMySQLSession() {
  mrs::Counter<kEntityCounterMySQLConnectionsActive>::increment();
}

CountedMySQLSession::~CountedMySQLSession() {
  mrs::Counter<kEntityCounterMySQLConnectionsActive>::increment(-1);
}

void CountedMySQLSession::allow_failure_at_next_query() {
  // called as the connection leaves its pool: what it does from here on is
  // one request's
  reconnect_at_next_query_ = true;
  changed_rows_ = false;
}

void CountedMySQLSession::throw_if_write_refused(const Error &e) const {
  if (e.code() == ER_OPTION_PREVENTS_STATEMENT && !changed_rows_ && provider_ &&
      provider_->is_dynamic())
    throw WriteRefused(e);
}

CountedMySQLSession::ConnectionParameters
CountedMySQLSession::get_connection_parameters() const {
  return connection_params_;
}

void CountedMySQLSession::report_node_failure(
    const Error &e, const ConnectionParameters &params) {
  // also a write refused by read_only (1290): the node stays in service, so
  // the request is not answered as a node failure, but the provider should
  // see at once that the writes have to move
  if (provider_ &&
      (is_node_failure(e.code()) || e.code() == ER_OPTION_PREVENTS_STATEMENT))
    provider_->report_failure(params.conn_opts.destination);
}

bool CountedMySQLSession::on_supported_node() const {
  return !provider_ ||
         provider_->is_node_supported(connection_params_.conn_opts.destination);
}

bool CountedMySQLSession::is_reusable() {
  return is_connected() && !has_data_on_socket() &&
         !mrsd::is_client_error(last_errno());
}

bool CountedMySQLSession::reconnected_after(const Error &e) {
  report_node_failure(e, connection_params_);

  // Only the first statement of a connection taken from a pool runs again,
  // and only when the server closed the connection while it was idle. With
  // failover a connection lost while waiting for the answer is not that: the
  // node may have died after it ran the statement, which another node would
  // then run a second time. An idle connection the server closed is found
  // when it is taken from the pool.
  if (!reconnect_at_next_query_) return false;
  const bool not_sent = e.code() == CR_SERVER_GONE_ERROR;
  const bool lost =
      e.code() == CR_SERVER_LOST || e.code() == CR_SERVER_LOST_EXTENDED;
  const bool failover = provider_ && provider_->is_dynamic();
  if (!not_sent && !(lost && !failover)) return false;

  try {
    reconnect();
  } catch (...) {
    return false;
  }
  return true;
}

void CountedMySQLSession::reconnect() {
  auto params = connection_params_;
  // the same node while the provider still gives it out: another one of a
  // fixed list may be down, and is not what closed this connection
  if (provider_ && !on_supported_node())
    params.conn_opts.destination =
        provider_->require_node(DestinationProvider::kNoWait);
  disconnect();
  // a copy: connect_and_set_opts() assigns to initial_sqls_
  try {
    connect_and_set_opts(params, Sqls{initial_sqls_});
  } catch (...) {
    // connected, but a statement that sets the session up failed: not a
    // connection to use, and one that is_connected() would let a pool reuse
    if (is_connected()) disconnect();
    throw;
  }
}

void CountedMySQLSession::execute_initial_sqls() {
  for (const auto &sql : initial_sqls_) {
    execute(sql);
  }
  if (track_own_gtids_) {
    // restd: MariaDB has no session_track_gtids; the GTID of the session's
    // last write is @@last_gtid, which the answer of each statement that
    // changes it then carries (read in mrs/monitored/gtid_functions.cc). The
    // other tracked
    // variables stay.
    try {
      execute(
          "SET SESSION session_track_system_variables = IF("
          "FIND_IN_SET('last_gtid', @@session_track_system_variables) OR "
          "@@session_track_system_variables = '*', "
          "@@session_track_system_variables, CONCAT_WS(',', "
          "NULLIF(@@session_track_system_variables, ''), 'last_gtid'))");
    } catch (const Error &) {
      // a server that doesn't track it: answers carry no GTID then, as on
      // one without a binary log
    }
  }
}

CountedMySQLSession::Sqls CountedMySQLSession::get_initial_sqls() const {
  return initial_sqls_;
}

void CountedMySQLSession::connect_and_set_opts(
    const ConnectionParameters &connection_params, const Sqls &initial_sqls) {
  connection_params_ = connection_params;
  initial_sqls_ = initial_sqls;

  try {
    connect(connection_params);
  } catch (const Error &e) {
    report_node_failure(e, connection_params);
    throw;
  }
  reconnect_at_next_query_ = false;
  execute_initial_sqls();
}

void CountedMySQLSession::connect(
    const ConnectionParameters &connection_params) {
  std::string host;
  uint16_t port{};
  std::string unix_socket;

  if (connection_params.conn_opts.destination.is_tcp()) {
    const auto dest = connection_params.conn_opts.destination.as_tcp();
    host = dest.hostname();
    port = dest.port();
  } else {
    const auto dest = connection_params.conn_opts.destination.as_local();
    unix_socket = dest.path();
  }

  const auto &opt = connection_params.ssl_opts;
  set_ssl_options(opt.ssl_mode, opt.tls_version, opt.ssl_cipher, opt.ca,
                  opt.capath, opt.crl, opt.crlpath);

  MySQLSession::connect(host, port, connection_params.conn_opts.username,
                        connection_params.conn_opts.password, unix_socket,
                        connection_params.conn_opts.default_schema,
                        connection_params.conn_opts.connect_timeout,
                        connection_params.conn_opts.read_timeout,
                        connection_params.conn_opts.extra_client_flags);
  enable_backslash_escapes();
}

void CountedMySQLSession::enable_backslash_escapes() {
  MySQLSession::execute(kSetSqlModeWithBackslashEscapes);
}

void CountedMySQLSession::connect(const std::string &host, unsigned int port,
                                  const std::string &username,
                                  const mysql_harness::SecureString &password,
                                  const std::string &unix_socket,
                                  const std::string &default_schema,
                                  int connect_timeout, int read_timeout,
                                  unsigned long extra_client_flags) {
  MySQLSession::connect(host, port, username, password, unix_socket,
                        default_schema, connect_timeout, read_timeout,
                        extra_client_flags);
  reconnect_at_next_query_ = false;

  auto dest = !unix_socket.empty()
                  ? mysql_harness::Destination(
                        mysql_harness::LocalDestination(unix_socket))
                  : mysql_harness::Destination(
                        mysql_harness::TcpDestination(host, port));

  connection_params_.conn_opts.destination = dest;
  connection_params_.conn_opts.username = username;
  connection_params_.conn_opts.password = password;
  connection_params_.conn_opts.default_schema = default_schema;
  connection_params_.conn_opts.connect_timeout = connect_timeout;
  connection_params_.conn_opts.read_timeout = read_timeout;
  connection_params_.conn_opts.extra_client_flags = extra_client_flags;
  enable_backslash_escapes();
}

void CountedMySQLSession::connect(const MySQLSession &other,
                                  const std::string &username,
                                  const mysql_harness::SecureString &password) {
  auto other_counted = dynamic_cast<const CountedMySQLSession *>(&other);
  assert(other_counted && "Must be instance of CountedMySQLSession.");
  auto params = other_counted->get_connection_parameters();
  auto sqls = other_counted->get_initial_sqls();
  params.conn_opts.username = username;
  params.conn_opts.password = password;

  connect_and_set_opts(params, sqls);
}

void CountedMySQLSession::change_user(
    const std::string &user, const mysql_harness::SecureString &password,
    const std::string &db) {
  mrs::Counter<kEntityCounterMySQLChangeUser>::increment();
  CHECK_DISCONNECTION_VOID(MySQLSession::change_user(user, password, db));
  // restd: record the new account first, so that a failing SET still leaves
  // the parameters matching the account the session runs as
  connection_params_.conn_opts.username = user;
  connection_params_.conn_opts.password = password;
  connection_params_.conn_opts.default_schema = db;
  enable_backslash_escapes();
}

void CountedMySQLSession::reset() {
  MySQLSession::reset();
  enable_backslash_escapes();
}

uint64_t CountedMySQLSession::prepare(const std::string &query) {
  mrs::Counter<kEntityCounterMySQLPrepare>::increment();
  CHECK_DISCONNECTION_RETURN(MySQLSession::prepare(query));
}

void CountedMySQLSession::prepare_execute_with_bind_parameters(
    uint64_t ps_id, std::vector<MYSQL_BIND> bind_parameters,
    const ResultRowProcessor &processor, const FieldValidator &validator,
    const OnResultSetEnd &on_resultset_end) {
  mrs::Counter<kEntityCounterMySQLPrepareExecute>::increment();
  // what it ran isn't known here (a routine, as a rule): as if it wrote
  changed_rows_ = true;
  CHECK_DISCONNECTION_VOID(MySQLSession::prepare_execute_with_bind_parameters(
      ps_id, bind_parameters, processor, validator, on_resultset_end));
}

void CountedMySQLSession::prepare_remove(uint64_t ps_id) {
  mrs::Counter<kEntityCounterMySQLPrepareRemove>::increment();
  CHECK_DISCONNECTION_VOID(MySQLSession::prepare_remove(ps_id));
}

void CountedMySQLSession::execute(const std::string &query) {
  mrs::Counter<kEntityCounterMySQLQueries>::increment();
  const auto run = [&] {
    MySQLSession::execute(query);
    if (affected_rows() > 0) changed_rows_ = true;
  };
  CHECK_DISCONNECTION_VOID(run());
}

void CountedMySQLSession::query(const std::string &query,
                                const ResultRowProcessor &processor,
                                const FieldValidator &validator) {
  mrs::Counter<kEntityCounterMySQLQueries>::increment();
  const auto run = [&] {
    // a statement without a result set that changed rows wrote; with one,
    // the count is of the rows it returned
    bool has_result = false;
    MySQLSession::query(query, processor,
                        [&](unsigned number, MYSQL_FIELD *fields) {
                          has_result = true;
                          validator(number, fields);
                        });
    if (!has_result && affected_rows() > 0) changed_rows_ = true;
  };
  CHECK_DISCONNECTION_VOID(run());
}

std::unique_ptr<MySQLSession::ResultRow> CountedMySQLSession::query_one(
    const std::string &query, const FieldValidator &validator) {
  mrs::Counter<kEntityCounterMySQLQueries>::increment();
  CHECK_DISCONNECTION_RETURN(MySQLSession::query_one(query, validator));
}

std::unique_ptr<MySQLSession::ResultRow> CountedMySQLSession::query_one(
    const std::string &query) {
  // It calls query_one with two arguments. There is no need to count this
  // call.
  CHECK_DISCONNECTION_RETURN(MySQLSession::query_one(query));
}

}  // namespace collector
