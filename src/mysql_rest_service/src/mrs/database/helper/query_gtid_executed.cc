/* Copyright (c) 2023, 2026, Oracle and/or its affiliates.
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
   GNU General Public License, version 2.0, for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA */

#include "mrs/database/helper/query_gtid_executed.h"

#include "helper/string/from.h"
#include "mysql/harness/string_utils.h"
#include "mysql/harness/logging/logging.h"

IMPORT_LOG_FUNCTIONS()

namespace mrs {
namespace database {

// restd: MariaDB's side of upstream's helpers (gtid_executed, GTID_SUBSET,
// WAIT_FOR_EXECUTED_GTID_SET on MySQL).

namespace {

GtidSets parse_position(const char *position) {
  GtidSets result;
  if (!position) return result;
  for (const auto &gtid : mysql_harness::split_string(position, ',', false)) {
    GtidSet set;
    if (set.parse(gtid)) result.push_back(set);
  }
  return result;
}

}  // namespace

// What the server has: a GTID per domain. @@gtid_current_pos is right on a
// primary and on a replica; @@gtid_slave_pos is not on a primary.
GtidSets get_gtid_executed(mysqlrouter::MySQLSession *session) {
  auto row = session->query_one("SELECT @@gtid_current_pos");
  if (!row || !row->size()) return {};
  return parse_position((*row)[0]);
}

bool has_gtid(collector::CountedMySQLSession *session, GtidManager *cache,
              const Gtid &gtid) {
  const auto server = [session]() {
    return session->get_connection_parameters().conn_opts.destination;
  };
  if (cache->is_executed_on_server(server(), gtid) ==
      GtidAction::k_is_on_server)
    return true;
  const auto position = get_gtid_executed(session);
  // the server once more: a session whose connection was lost connects again
  // for the query, and that may be to another node
  cache->reinitialize(server(), position);
  return contains(position, gtid);
}

// MASTER_GTID_WAIT() waits for the replication to reach the GTID: on a
// primary it only times out, also for the primary's own writes. So only a
// server that replicates waits, and the caller has compared the position
// first. Not by the kind of the connection: a connection for reads may well
// be one to the primary.
bool wait_gtid_executed(mysqlrouter::MySQLSession *session, const Gtid &gtid,
                        uint64_t timeout) {
  // the answer has to come before the connection's read timeout: a longer
  // wait would end as a lost connection, not as "not there in time"
  const int k_margin = 5;
  const int read_timeout = session->read_timeout();
  if (read_timeout > k_margin &&
      timeout > static_cast<uint64_t>(read_timeout - k_margin))
    timeout = read_timeout - k_margin;

  mysqlrouter::sqlstring wait{
      "SELECT IF((SELECT VARIABLE_VALUE FROM information_schema.GLOBAL_STATUS "
      "WHERE VARIABLE_NAME = 'SLAVES_RUNNING') > 0, MASTER_GTID_WAIT(?, ?), "
      "-1)"};
  wait << gtid.to_string() << timeout;
  log_debug("query: %s", wait.str().c_str());
  auto row = session->query_one(wait);
  return row && row->size() && (*row)[0] && ::helper::to_int((*row)[0]) == 0;
}

}  // namespace database
}  // namespace mrs
