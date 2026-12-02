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

#ifndef ROUTER_SRC_REST_MRS_SRC_MRS_DATABASE_QUERY_AUTENTICATION_H_
#define ROUTER_SRC_REST_MRS_SRC_MRS_DATABASE_QUERY_AUTENTICATION_H_

#include <vector>

#include "helper/mysql_time.h"
#include "mrs/database/entry/auth_app.h"
#include "mrs/database/helper/query.h"
#include "mrs/database/query_entries_audit_log.h"

namespace mrs {
namespace database {

class QueryEntriesAuthApp : protected Query {
 public:
  using AuthApp = entry::AuthApp;
  using Entries = std::vector<AuthApp>;

 public:
  virtual const Entries &get_entries() = 0;
  virtual AuditLogPosition get_last_update() = 0;
  virtual void query_entries(MySQLSession *session) = 0;
};

// restd: one implementation (upstream kept one per schema version 2/3)
class QueryEntriesAuthAppImpl : public mrs::database::QueryEntriesAuthApp {
 public:
  QueryEntriesAuthAppImpl();

  AuditLogPosition get_last_update() override;
  void query_entries(MySQLSession *session) override;
  const Entries &get_entries() override;

 protected:
  Entries entries_;
  uint64_t audit_log_id_{0};
  // restd: the overlap window entries seen by the full load
  std::map<uint64_t, std::string> audit_log_seen_;
  void on_row(const ResultRow &r) override;
};


}  // namespace database
}  // namespace mrs

#endif  // ROUTER_SRC_REST_MRS_SRC_MRS_DATABASE_QUERY_AUTENTICATION_H_
