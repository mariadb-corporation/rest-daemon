/*
  Copyright (c) 2022, 2026, Oracle and/or its affiliates.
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

#include "mrs/database/query_entry_group_row_security.h"

#include <map>
#include <string_view>

#include "mrs/database/metadata_schema.h"
#include "mysql/harness/logging/logging.h"

IMPORT_LOG_FUNCTIONS()

namespace mrs {
namespace database {

bool QueryEntryGroupRowSecurity::query_group_row_security(
    MySQLSession *session, entry::UniversalId db_object_id) {
  row_group_security_.clear();
  query_ = {
      metadata_query("SELECT group_hierarchy_type_id, row_group_ownership_column, level, "
      "match_level FROM "
      "mariadb_rest_service.mrs_rest_object_row_group_security WHERE "
      "rest_object_id=?")};
  query_ << db_object_id;
  execute(session);

  return true;
}

QueryEntryGroupRowSecurity::RowGroupsSecurity &
QueryEntryGroupRowSecurity::get_result() {
  return row_group_security_;
}

void QueryEntryGroupRowSecurity::on_row(const ResultRow &row) {
  if (row.size() < 1) return;

  helper::MySQLRow mysql_row(row, metadata_, num_of_metadata_);
  // restd: by the ENUM's names; `match_level + 0` counts from 1, MatchLevel
  // from 0.
  bool known = true;
  auto converter = [&known](MatchLevel *out_ml, const char *db_value) {
    static const std::map<std::string_view, MatchLevel> k_levels{
        {"HIGHER", MatchLevel::kHigher},
        {"EQUAL OR HIGHER", MatchLevel::kEqualOrHigher},
        {"EQUAL", MatchLevel::kEqual},
        {"LOWER OR EQUAL", MatchLevel::kLowerOrEqual},
        {"LOWER", MatchLevel::kLower}};
    auto it = db_value ? k_levels.find(db_value) : k_levels.end();
    known = it != k_levels.end();
    *out_ml = known ? it->second : MatchLevel::kLower;
  };

  auto &entry = row_group_security_.emplace_back();

  mysql_row.unserialize(&entry.hierarhy_id);
  mysql_row.unserialize(&entry.row_group_ownership_column);
  mysql_row.unserialize(&entry.level);
  mysql_row.unserialize_with_converter(&entry.match, converter);

  if (!known) {
    // `level < 0` holds for no group (level is unsigned): only the rows
    // without a group stay readable.
    entry.level = 0;
    log_error(
        "Row group security on column '%s' has an unknown match level: no "
        "group's rows are readable.",
        entry.row_group_ownership_column.c_str());
  }
}

}  // namespace database
}  // namespace mrs
