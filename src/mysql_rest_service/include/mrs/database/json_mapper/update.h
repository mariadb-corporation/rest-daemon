/*
 * Copyright (c) 2024, 2026, Oracle and/or its affiliates.
 * Copyright (c) 2026, 2027, MariaDB plc.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 2.0,
 * as published by the Free Software Foundation.
 *
 * This program is designed to work with certain software (including
 * but not limited to OpenSSL) that is licensed under separate terms,
 * as designated in a particular file or component or in included license
 * documentation.  The authors of MySQL and, with respect to its
 * modifications and additions, MariaDB plc hereby grant you an additional
 * permission to link the program and your derivative works with the
 * separately licensed software that they have either included with
 * the program or referenced in the documentation.
 *
 * This program is distributed in the hope that it will be useful,  but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See
 * the GNU General Public License, version 2.0, for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software Foundation, Inc.,
 * 51 Franklin St, Fifth Floor, Boston, MA 02110-1301 USA
 */

#ifndef ROUTER_SRC_MYSQL_REST_SERVICE_SRC_MRS_DATABASE_JSON_MAPPER_VIEW_UPDATE_H_
#define ROUTER_SRC_MYSQL_REST_SERVICE_SRC_MRS_DATABASE_JSON_MAPPER_VIEW_UPDATE_H_

#ifdef RAPIDJSON_NO_SIZETYPEDEFINE
#include "my_rapidjson_size_t.h"
#endif

#include <rapidjson/document.h>
#include <list>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include "mrs/database/entry/object.h"
#include "mrs/database/filter_object_generator.h"
#include "mrs/database/helper/object_row_ownership.h"
#include "mrs/database/helper/query.h"
#include "mrs/database/json_mapper/change.h"
#include "mrs/database/json_mapper/common.h"
#include "mrs/database/json_mapper/errors.h"
#include "mrs/database/json_mapper/insert.h"
#include "mrs/database/json_mapper/select.h"
#include "mysqlrouter/utils_sqlstring.h"

namespace mrs {
namespace database {
namespace dv {

// Changes the columns of a row whose values are not those of the current row.
class RowUpdate : public RowChangeOperation {
 public:
  RowUpdate(std::shared_ptr<JsonMappingUpdater::Operation> parent,
            std::shared_ptr<Table> table, const PrimaryKeyColumnValues &pk,
            const ObjectRowOwnership &row_ownership);

  void run(MySQLSession *session) override;

  void process_to_many(const ForeignKeyReference &fk,
                       JSONInputArray input) override;

  void on_value(const Column &column,
                const JSONInputObject::MemberReference &value) override;

  void on_value(const Column &column,
                const mysqlrouter::sqlstring &value) override;

  void on_no_value(const Column &column,
                   const JSONInputObject::MemberReference &) override;

 protected:
  bool row_exists() const override { return true; }

 private:
  // unchanged dates and times, which ON UPDATE CURRENT_TIMESTAMP would change
  std::vector<std::string> kept_columns_;

  mysqlrouter::sqlstring update_sql() const;
};

// restd: sets the foreign key of the rows of a nested list, or of the given
// ones of them, to NULL
class RowUnlinkReferencing : public JsonMappingUpdater::Operation {
 public:
  RowUnlinkReferencing(std::shared_ptr<JsonMappingUpdater::Operation> parent,
                       const ForeignKeyReference &fk,
                       std::vector<PrimaryKeyColumnValues> rows,
                       const ObjectRowOwnership &row_ownership)
      : Operation(std::move(parent), fk.ref_table, row_ownership),
        fk_(fk),
        rows_(std::move(rows)) {}

  void run(MySQLSession *session) override;

 private:
  void process_to_many(const ForeignKeyReference &, JSONInputArray) override {}
  void process_to_one(const ForeignKeyReference &, JSONInputObject) override {}

  const ForeignKeyReference &fk_;
  std::vector<PrimaryKeyColumnValues> rows_;
};

std::shared_ptr<RowUpdate> make_row_update(
    std::shared_ptr<JsonMappingUpdater::Operation> parent,
    std::shared_ptr<Table> table, const PrimaryKeyColumnValues &pk,
    const ObjectRowOwnership &row_ownership);

}  // namespace dv
}  // namespace database
}  // namespace mrs

#endif  // ROUTER_SRC_MYSQL_REST_SERVICE_SRC_MRS_DATABASE_JSON_MAPPER_VIEW_UPDATE_H_
