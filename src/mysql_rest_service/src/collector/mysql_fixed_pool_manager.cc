/*
  Copyright (c) 2025, 2026, Oracle and/or its affiliates.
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

#include "collector/mysql_fixed_pool_manager.h"
#include "mrsd/compat_client.h" // restd: is_client_error

#include <vector>

#include "helper/json/rapid_json_to_struct.h"
#include "helper/json/text_to.h"
#include "mrs/router_observation_entities.h"

#include "mysql/harness/logging/logging.h"
#include "mysqlrouter/mysql_session.h"
#include "mysqlrouter/utils_sqlstring.h"

IMPORT_LOG_FUNCTIONS()

namespace collector {

using Object = MysqlFixedPoolManager::Object;

Object MysqlFixedPoolManager::MysqlCacheCallbacks::object_allocate(bool) {
  throw db_pool_exhausted();
}

void MysqlFixedPoolManager::MysqlCacheCallbacks::object_remove(Object obj) {
  mrs::Counter<kEntityCounterMySQLConnectionsClosed>::increment();
  delete obj;
}

// restd: the pool keeps every connection, usable or not. Upstream dropped
// the lost ones, and with the last one gone every request of the session
// was answered 429. get_instance() connects them again.
bool MysqlFixedPoolManager::MysqlCacheCallbacks::object_before_cache(Object,
                                                                     bool) {
  return true;
}

bool MysqlFixedPoolManager::MysqlCacheCallbacks::object_retrived_from_cache(
    Object) {
  return true;
}

MysqlFixedPoolManager::CachedObject MysqlFixedPoolManager::get_instance() {
  // returned to the pool if the reconnect throws
  auto session = cache_manager_.get_instance(false);
  auto *connection = session.get();

  const auto node =
      connection->get_connection_parameters().conn_opts.destination;
  if (!connection->is_connected() || connection->has_data_on_socket() ||
      mrsd::is_client_error(connection->last_errno()) ||
      (destination_ && !destination_->is_node_supported(node))) {
    connection->reconnect();
    mrs::Counter<kEntityCounterMySQLConnectionsCreated>::increment();
  } else {
    mrs::Counter<kEntityCounterMySQLConnectionsReused>::increment();
    connection->allow_failure_at_next_query();
  }

  return session;
}

namespace {

MysqlFixedPoolManager::ConnectionParameters
new_connection_params(DestinationProvider *destination, const std::string &user,
                      const mysql_harness::SecureString &password) {
  MysqlFixedPoolManager::ConnectionParameters result;
  // no wait: this runs on the thread of a login request, and a provider that
  // follows a cluster would hold it until a node is usable
  const auto node = destination->get_node(DestinationProvider::kNoWait);

  if (!node.has_value())
    throw NoDestinationError("No MariaDB node is available.");
  log_debug("MysqlFixedPoolManager::new_connection_params address:%s",
            node->str().c_str());

  result.conn_opts.username = user;
  result.conn_opts.password = password;

  result.conn_opts.destination = *node;

  result.conn_opts.extra_client_flags = CLIENT_FOUND_ROWS;

  const auto &ssl = destination->get_ssl_configuration();
  result.ssl_opts.ssl_mode = ssl.ssl_mode_;
  result.ssl_opts.ca = ssl.ssl_ca_file_;
  result.ssl_opts.capath = ssl.ssl_ca_path_;
  result.ssl_opts.crl = ssl.ssl_crl_file_;
  result.ssl_opts.crlpath = ssl.ssl_crl_path_;
  result.ssl_opts.ssl_cipher = ssl.ssl_ciphers_;
  result.ssl_opts.tls_version = ssl.tls_version_;

  return result;
}

// restd: upstream enabled all the account's roles on each pooled connection
// (SET ROLE ALL). MariaDB activates one role at a time: when none is active
// (no default role) and the account has exactly one granted role, activate
// that one; with several, the default role is the only choice, so say so.
// Returns the statement run, for the connection to run after a reconnect.
CountedMySQLSession::Sqls activate_role(mysqlrouter::MySQLSession *session) {
  try {
    auto current = session->query_one("SELECT CURRENT_ROLE()");
    if (current && (*current)[0])
      return {}; // the default role is active

    // GRANTEE is 'user'@'host', CURRENT_USER() is user@host
    std::vector<std::string> roles;
    const mysqlrouter::MySQLSession::ResultRowProcessor collect =
        [&roles](const mysqlrouter::MySQLSession::ResultRow &row) {
          if (row[0])
            roles.emplace_back(row[0]);
          return true;
        };
    const mysqlrouter::MySQLSession::FieldValidator no_check =
        [](unsigned, MYSQL_FIELD *) {};
    session->query(
        "SELECT ROLE_NAME FROM information_schema.APPLICABLE_ROLES"
        " WHERE GRANTEE IN (CURRENT_USER(),"
        " CONCAT('\\'', REPLACE(CURRENT_USER(), '@', '\\'@\\''), '\\''))",
        collect, no_check);

    if (roles.size() == 1) {
      const std::string set_role =
          (mysqlrouter::sqlstring("SET ROLE !") << roles[0]).str();
      session->execute(set_role);
      return {set_role};
    }
    if (roles.size() > 1) {
      log_warning(
          "Pass-through account '%s' has %zu roles and no default role; only "
          "one role can be active on MariaDB, set one with SET DEFAULT ROLE",
          (*session->query_one("SELECT CURRENT_USER()"))[0], roles.size());
    }
  } catch (const mysqlrouter::MySQLSession::Error &e) {
    log_debug("activate_role: %s", e.what());
  }
  return {};
}

} // namespace

void MysqlFixedPoolManager::init(DestinationProvider *destination,
                                 const std::string &user,
                                 const mysql_harness::SecureString &password) {
  destination_ = destination;
  auto conn_params = new_connection_params(destination, user, password);

  for (size_t i = 0; i < num_instances_; i++) {
    std::unique_ptr<CountedMySQLSession> obj{new CountedMySQLSession()};
    obj->set_destination_provider(destination);
    obj->connect_and_set_opts(conn_params, {});
    mrs::Counter<kEntityCounterMySQLConnectionsCreated>::increment();

    obj->set_initial_sqls(activate_role(obj.get())); // restd: see above

    CachedObject cached{&cache_manager_, false, obj.release()};

    cache_manager_.return_instance(cached);
  }
}

} // namespace collector
