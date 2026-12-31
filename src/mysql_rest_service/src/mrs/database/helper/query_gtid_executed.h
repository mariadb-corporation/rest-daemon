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

#ifndef ROUTER_SRC_MYSQL_REST_SERVICE_SRC_MRS_DATABASE_HELPER_QUERY_GTID_EXECUTED_H_
#define ROUTER_SRC_MYSQL_REST_SERVICE_SRC_MRS_DATABASE_HELPER_QUERY_GTID_EXECUTED_H_

#include <optional>

#include "mysqlrouter/mysql_session.h"
#include "mysqlrouter/utils_sqlstring.h"

#include "collector/counted_mysql_session.h"
#include "helper/string/from.h"
#include "mrs/database/entry/universal_id.h"
#include "mrs/database/helper/gtid.h"
#include "mrs/gtid_manager.h"

namespace mrs {
namespace database {

/// The server's position.
GtidSets get_gtid_executed(mysqlrouter::MySQLSession *session);

/// Whether the session's server has the GTID: by what `cache` knows of that
/// server, else by the server's position, which the cache then takes.
bool has_gtid(collector::CountedMySQLSession *session, GtidManager *cache,
              const Gtid &gtid);

/// Waits up to `timeout` seconds for a replica to get a GTID that it hasn't
/// got (see has_gtid()). False at once on a server that doesn't replicate.
bool wait_gtid_executed(mysqlrouter::MySQLSession *session, const Gtid &gtid,
                        uint64_t timeout);

}  // namespace database
}  // namespace mrs

#endif  // ROUTER_SRC_MYSQL_REST_SERVICE_SRC_MRS_DATABASE_HELPER_QUERY_GTID_EXECUTED_H_
