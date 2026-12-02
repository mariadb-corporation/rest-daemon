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

#include "mrs/database/query_entries_url_host.h"
#include "mrs/database/metadata_schema.h"

#include <string>

#include "helper/mysql_row.h"
#include "mrs/database/query_entries_audit_log.h"
#include "mysql/harness/string_utils.h"

namespace mrs {
namespace database {

QueryEntriesUrlHost::QueryEntriesUrlHost() {
  // Alias `url_host_id` used by QueryChangesUrlHost
  query_ =
      metadata_query("SELECT * FROM (SELECT h.id as url_host_id, h.name, GROUP_CONCAT(a.alias "
      "SEPARATOR ',')"
      "    FROM mariadb_rest_service.`url_host` as h LEFT JOIN"
      "    mariadb_rest_service.`url_host_alias` as a"
      "    on h.id = a.url_host_id"
      "    GROUP BY h.id) as parent ");
}

AuditLogPosition QueryEntriesUrlHost::get_last_update() {
  return {audit_log_id_, audit_log_seen_};
}

void QueryEntriesUrlHost::query_entries(MySQLSession *session) {
  entries.clear();

  auto audit_log_position = query_audit_log_position(session);
  execute(session);

  audit_log_id_ = audit_log_position.id;
  audit_log_seen_ = std::move(audit_log_position.seen);
}

void QueryEntriesUrlHost::on_row(const ResultRow &row) {
  using MySQLRow = helper::MySQLRow;
  entries.emplace_back();

  MySQLRow mysql_row(row, metadata_, num_of_metadata_);
  UrlHost &entry = entries.back();

  mysql_row.unserialize(&entry.id);
  mysql_row.unserialize(&entry.name);
  mysql_row.unserialize_with_converter(&entry.aliases,
                                       MySQLRow::set_from_string);
}

}  // namespace database
}  // namespace mrs
