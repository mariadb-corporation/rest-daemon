/*
 * Copyright (c) 2023, 2026, Oracle and/or its affiliates.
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

#ifndef ROUTER_SRC_MYSQL_REST_SERVICE_SRC_MRS_DATABASE_JSON_MAPPER_VIEW_COMMON_H_
#define ROUTER_SRC_MYSQL_REST_SERVICE_SRC_MRS_DATABASE_JSON_MAPPER_VIEW_COMMON_H_

#ifdef RAPIDJSON_NO_SIZETYPEDEFINE
#include "my_rapidjson_size_t.h"
#endif

#include <rapidjson/document.h>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include "helper/json/rapid_json_to_text.h"
#include "helper/json/to_sqlstring.h"
#include "mrs/database/entry/object.h"
#include "mrs/database/filter_object_generator.h"
#include "mrs/database/helper/object_row_ownership.h"
#include "mrs/database/helper/query.h"
#include "mrs/database/json_mapper/errors.h"
#include "mrs/database/json_mapper/select.h"
#include "mrs/database/query_uuid.h"
#include "mrs/interface/query_retry.h"
#include "mysqlrouter/utils_sqlstring.h"

namespace mrs {
namespace database {
namespace dv {

using namespace helper::json::sql;

using MySQLSession = mysqlrouter::MySQLSession;

mysqlrouter::sqlstring join_sqlstrings(
    const std::vector<mysqlrouter::sqlstring> &strings, const std::string &sep);

// restd: a JSON value as an SQL literal for a column. A number or a boolean
// for a text column is its text, quoted: unquoted, MariaDB compares the
// column as a number, and `name` = 0 matches every name that is no number.
// The text of an integer for an integer column is the number: clients that
// read a BIGINT as a string send it as one.
mysqlrouter::sqlstring column_value(const Column &column,
                                    const rapidjson::Value &value);

// restd: the primary key of the row `value` stands for, empty if it does not
// have all of it. A key column that is not in the document is taken from what
// it references: the row's parent (`link` and `parent_pk`, for the rows of a
// nested list), or a nested object (the `actor` of a `film_actor` row).
PrimaryKeyColumnValues row_key(
    const Table &table, const rapidjson::Value &value,
    const ForeignKeyReference *link = nullptr,
    const PrimaryKeyColumnValues *parent_pk = nullptr);

// restd: whether `pk` has the value of the column (not yet, for a generated
// key)
bool is_known(const PrimaryKeyColumnValues &pk, const std::string &column);

// restd: as rapidjson's ==, which compares each member of an object with all
// of the other: a client could keep the server busy with a large one
bool same_json(const rapidjson::Value &a, const rapidjson::Value &b);

// restd: whether both stand for the same value of the column
bool same_value(const Column &column, const rapidjson::Value &a,
                const rapidjson::Value &b);

// restd: the types a column with ON UPDATE CURRENT_TIMESTAMP can have
bool is_date_and_time(const std::string &datatype);

std::string key_to_string(const PrimaryKeyColumnValues &pk);

// restd: moves the fields of unnested objects to where a request has them
void unnest_row(const Table &table, rapidjson::Value *row,
                rapidjson::Document::AllocatorType &allocator);

void validate_primary_key_values(const entry::JsonMapping &view,
                                 const ObjectRowOwnership &row_ownership,
                                 PrimaryKeyColumnValues &pk_values);

}  // namespace dv
}  // namespace database
}  // namespace mrs

#endif  // ROUTER_SRC_MYSQL_REST_SERVICE_SRC_MRS_DATABASE_JSON_MAPPER_VIEW_COMMON_H_
