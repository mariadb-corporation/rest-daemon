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

#include <algorithm>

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

bool contains(const GtidSets &position, const std::string &gtid) {
  const Gtid wanted{gtid};
  return std::any_of(
      position.begin(), position.end(),
      [&wanted](const auto &set) { return set.contains(wanted); });
}

}  // namespace

// What the server has: a GTID per domain. @@gtid_current_pos is right on a
// primary and on a replica; @@gtid_slave_pos is not on a primary.
GtidSets get_gtid_executed(mysqlrouter::MySQLSession *session) {
  auto row = session->query_one("SELECT @@gtid_current_pos");
  if (!row || !row->size()) return {};
  return parse_position((*row)[0]);
}

bool is_gtid_executed(mysqlrouter::MySQLSession *session,
                      const std::string &gtid) {
  return contains(get_gtid_executed(session), gtid);
}

// MASTER_GTID_WAIT() waits for the replication to reach the GTID: on a
// primary it only times out, also for the primary's own writes. So the
// position is compared first, and only a server that replicates waits for
// what it hasn't got.
bool wait_gtid_executed(mysqlrouter::MySQLSession *session,
                        const std::string &gtid, uint64_t timeout) {
  auto row = session->query_one(
      "SELECT @@gtid_current_pos, (SELECT VARIABLE_VALUE FROM "
      "information_schema.GLOBAL_STATUS WHERE VARIABLE_NAME = "
      "'SLAVES_RUNNING')");
  if (!row || row->size() < 2) return false;
  if (contains(parse_position((*row)[0]), gtid)) return true;
  const bool replicates = (*row)[1] && ::helper::to_int((*row)[1]) > 0;
  if (!replicates) return false;

  mysqlrouter::sqlstring wait{"SELECT MASTER_GTID_WAIT(?, ?)"};
  wait << gtid << timeout;
  log_debug("query: %s", wait.str().c_str());
  row = session->query_one(wait);
  return row && row->size() && (*row)[0] && ::helper::to_int((*row)[0]) == 0;
}

}  // namespace database
}  // namespace mrs
