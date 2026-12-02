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

#include "mrs/database/query_changes_auth_user.h"

#include <string>
#include <vector>

#include "helper/container/any_of.h"
#include "mrs/database/query_entries_audit_log.h"

namespace mrs {
namespace database {

using UserManager = mrs::users::UserManager;

QueryChangesAuthUser::QueryChangesAuthUser(const uint64_t last_audit_log_id) {
  audit_log_id_ = last_audit_log_id;
}

void QueryChangesAuthUser::query_changed_ids(MySQLSession *session) {
  uint64_t max_audit_log_id = audit_log_id_;

  // The first run is done on the init, we only use it to determine te initial
  // audit_log_id for the future.

  entries_fetched.clear();

  // restd: upstream read mrs_user only, so a role granted to or revoked from
  // a cached user, or any change to a role's privileges, was not seen until
  // a restart.
  //
  // The audit rows of these tables carry the user id as their row id, so
  // only that user is reloaded. A new row grants something too, thus every
  // change is reported as an UPDATE (the cache skips an INSERT).
  static const std::vector<std::string> k_per_user_tables{
      "mrs_user_has_role", "mrs_user_has_group", "mrs_user_hierarchy"};
  // The rows of these carry a role or group id; any change may affect
  // every user holding it, so all users are reloaded.
  static const std::vector<std::string> k_all_users_tables{
      "mrs_role", "mrs_privilege", "mrs_user_group", "mrs_user_group_has_role",
      "mrs_user_group_hierarchy"};
  static const std::vector<std::string> k_tables = [] {
    std::vector<std::string> tables{"mrs_user"};
    tables.insert(tables.end(), k_per_user_tables.begin(),
                  k_per_user_tables.end());
    tables.insert(tables.end(), k_all_users_tables.begin(),
                  k_all_users_tables.end());
    return tables;
  }();

  audit_entries_.query_entries(session, k_tables, audit_log_id_);

  bool all_users = false;
  for (const auto &audit_entry : audit_entries_.entries) {
    if (max_audit_log_id < audit_entry.id) max_audit_log_id = audit_entry.id;
    if (first_run_) continue;

    if (helper::container::any_of(k_all_users_tables, audit_entry.table)) {
      all_users = true;
      continue;
    }

    const std::string op = audit_entry.table == "mrs_user"
                               ? audit_entry.op
                               : std::string{UserManager::k_op_update};

    if (audit_entry.old_table_id.has_value())
      entries_fetched.push_back(
          std::make_pair(audit_entry.old_table_id.value(), op));

    if (audit_entry.new_table_id.has_value())
      entries_fetched.push_back(
          std::make_pair(audit_entry.new_table_id.value(), op));
  }

  if (all_users)
    entries_fetched.push_back(
        std::make_pair(entry::UniversalId{}, UserManager::k_op_all_users));

  audit_log_id_ = max_audit_log_id;
  if (first_run_) first_run_ = false;
}

}  // namespace database
}  // namespace mrs
