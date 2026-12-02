/*
 Copyright (c) 2021, 2026, Oracle and/or its affiliates.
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

#include "mrs/database/query_entries_content_file.h"
#include "mrs/database/metadata_schema.h"

#include "helper/mysql_row.h"
#include "mrs/database/query_entries_audit_log.h"

namespace mrs {
namespace database {
const mysqlrouter::sqlstring k_option_field{",f.options "};

QueryEntriesContentFile::QueryEntriesContentFile() {
  query_ =
      metadata_query("SELECT * FROM (SELECT "
      "    f.id as content_file_id,"
      "    f.content_set_id as content_set_id,"
      "    f.request_path,"
      "    f.requires_auth,"
      "    f.enabled,"
      "    f.size !"
      " FROM mariadb_rest_service.content_file as f) as cf");
  query_ << k_option_field;
}

AuditLogPosition QueryEntriesContentFile::get_last_update() {
  return {audit_log_id_, audit_log_seen_};
}

void QueryEntriesContentFile::query_entries(MySQLSession *session) {
  entries.clear();

  auto audit_log_position = query_audit_log_position(session);
  execute(session);

  audit_log_id_ = audit_log_position.id;
  audit_log_seen_ = std::move(audit_log_position.seen);
}

void QueryEntriesContentFile::on_row(const ResultRow &row) {
  entries.emplace_back();

  helper::MySQLRow mysql_row(row, metadata_, num_of_metadata_);
  auto &entry = entries.back();

  mysql_row.unserialize(&entry.id);
  mysql_row.unserialize(&entry.content_set_id);
  mysql_row.unserialize(&entry.request_path);
  mysql_row.unserialize(&entry.requires_authentication);
  mysql_row.unserialize(&entry.enabled);
  mysql_row.unserialize(&entry.size);

  mysql_row.unserialize(&entry.options);

  entry.deleted = false;
}

}  // namespace database
}  // namespace mrs
