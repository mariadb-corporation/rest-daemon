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
#include "mysql/harness/logging/logging.h"

IMPORT_LOG_FUNCTIONS()

namespace mrs {
namespace database {

static bool expect_single_row_bool_value(
    std::unique_ptr<mysqlrouter::MySQLSession::ResultRow> row,
    const bool default_value = false) {
  if (row->size()) {
    return ::helper::to_int((*row)[0]) > 0;
  }

  return default_value;
}

static std::vector<std::string> expect_single_row_array_strings(
    std::unique_ptr<mysqlrouter::MySQLSession::ResultRow> row) {
  if (row->size()) {
    return mysql_harness::split_string((*row)[0], ',', false);
  }

  return {};
}

namespace {
// restd: upstream's MySQL GTID functions, parked: MariaDB has neither
// gtid_executed nor these functions, its GTIDs (domain-server-sequence) need
// their own implementation (Milestone 4, see PLAN.md). $asof is refused at
// parse time (FilterObjectGenerator::parse_asof), so this guard is a backstop.
void require_mysql_gtids(mysqlrouter::MySQLSession *session) {
  if (session->is_mariadb())
    throw std::runtime_error(
        "GTID based 'asof' requests are not supported on MariaDB yet");
}
}  // namespace

GtidSets get_gtid_executed(mysqlrouter::MySQLSession *session) {
  require_mysql_gtids(session);
  GtidSets result;
  mysqlrouter::sqlstring get_gtids{"select @@GLOBAL.gtid_executed"};
  auto gtidsets =
      expect_single_row_array_strings(session->query_one(get_gtids));

  for (const auto &gtidset : gtidsets) {
    GtidSet set;

    if (!set.parse(gtidset)) continue;
    result.push_back(set);
  }

  return result;
}

bool wait_gtid_executed(mysqlrouter::MySQLSession *session,
                        const mysqlrouter::sqlstring &gtid, uint64_t timeout) {
  require_mysql_gtids(session);
  mysqlrouter::sqlstring check_gtid{
      "SELECT 0=WAIT_FOR_EXECUTED_GTID_SET(?, ?)"};
  check_gtid << gtid << timeout;
  log_debug("query: %s", check_gtid.str().c_str());
  return expect_single_row_bool_value(session->query_one(check_gtid));
}

bool is_gtid_executed(mysqlrouter::MySQLSession *session,
                      const mysqlrouter::sqlstring &gtid) {
  require_mysql_gtids(session);
  mysqlrouter::sqlstring check_gtid{
      "SELECT GTID_SUBSET(?, @@GLOBAL.gtid_executed)"};
  check_gtid << gtid;
  log_debug("query: %s", check_gtid.str().c_str());
  return expect_single_row_bool_value(session->query_one(check_gtid));
}

}  // namespace database
}  // namespace mrs
