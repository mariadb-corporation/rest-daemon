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

#include "mrs/database/json_mapper/insert.h"
#include "helper/json/rapid_json_to_text.h"
#include "helper/json/to_sqlstring.h"
#include "mysqlrouter/base64.h"
namespace mrs {
namespace database {
namespace dv {

using namespace helper::json::sql;

namespace {

mysqlrouter::sqlstring generate_uuid(MySQLSession *session) {
  // query as base64 because query_one() will truncate \0 in binary strings
  // (should be fixed at the source)
  // restd: no UUID_TO_BIN(uuid, 1); the same time-swapped binary layout
  auto row = session->query_one(
      "SELECT TO_BASE64(UNHEX(CONCAT(SUBSTR(u,15,4),SUBSTR(u,10,4),"
      "SUBSTR(u,1,8),SUBSTR(u,20,4),SUBSTR(u,25,12)))) FROM "
      "(SELECT UUID() u) x");
  auto tmp = mysqlrouter::sqlstring("?");
  tmp << Base64::decode((*row)[0]);
  return tmp;
}

static std::function<mysqlrouter::sqlstring(MySQLSession *)> g_generate_uuid =
    generate_uuid;
}  // namespace

void RowInsert::run(MySQLSession *session) {
  run_before_operations(session);

  on_pre_insert(session);

  query_ = insert_sql();

  execute(session);

  on_post_insert(session);

  for (auto op : after_) {
    op->run(session);
  }
}

void RowInsert::process(JSONInputObject input) {
  if (!table_->with_insert()) throw_ENOINSERT(table_->table);

  RowChangeOperation::process(std::move(input));
}

void RowInsert::process_to_many(const ForeignKeyReference &fk,
                                JSONInputArray input) {
  assert(fk.to_many);

  if (!input.has_new()) return;

  for (const auto &row : input.new_array()) add_listed_row(fk, row);
}

mysqlrouter::sqlstring RowInsert::insert_sql() const {
  mysqlrouter::sqlstring sql;
  const bool is_root = parent_.expired();

  if (row_ownership_.enabled() && is_root) {
    sql = mysqlrouter::sqlstring{"INSERT INTO !.! (!, ?) VALUES (?, ?)"};

    sql << table_->schema << table_->table << row_ownership_.owner_column_name()
        << join_sqlstrings(columns_, ", ") << row_ownership_.owner_user_id()
        << join_sqlstrings(values_, ", ");
  } else {
    sql = mysqlrouter::sqlstring{"INSERT INTO !.! (?) VALUES (?)"};

    sql << table_->schema << table_->table << join_sqlstrings(columns_, ", ")
        << join_sqlstrings(values_, ", ");
  }

  return sql;
}

void AutoIncRowInsert::on_post_insert(MySQLSession *session) {
  if (auto pk = pk_.find(gen_id_column_->column_name);
      pk == pk_.end() || pk->second.str() == "NULL") {
    mysqlrouter::sqlstring tmp("?");
    tmp << session->last_insert_id();
    pk_[gen_id_column_->column_name] = std::move(tmp);

    // propagate PK to FK references
    for (auto op : after_) {
      op->on_parent_pk_resolved(pk_);
    }
  }
}

void ReverseUuidRowInsert::set_generate_uuid(
    std::function<mysqlrouter::sqlstring(MySQLSession *)> fn) {
  if (!fn)
    g_generate_uuid = generate_uuid;
  else
    g_generate_uuid = fn;
}

void ReverseUuidRowInsert::on_pre_insert(MySQLSession *session) {
  if (auto it = pk_.find(gen_id_column_->column_name);
      it == pk_.end() || it->second.str() == "NULL") {
    set_column_sql_value(*gen_id_column_, g_generate_uuid(session));

    // propagate PK to FK references
    for (auto op : after_) {
      op->on_parent_pk_resolved(pk_);
    }
  }
}

std::shared_ptr<RowInsert> make_row_insert(
    std::shared_ptr<JsonMappingUpdater::Operation> parent,
    std::shared_ptr<Table> table, const ObjectRowOwnership &row_ownership) {
  auto column = table->try_get_generated_id_column();

  if (!column) {
    return std::make_shared<RowInsert>(parent, table, row_ownership);
  } else {
    switch (column->id_generation) {
      case entry::IdGenerationType::REVERSE_UUID:
        return std::make_shared<ReverseUuidRowInsert>(parent, table, column,
                                                      row_ownership);

      case entry::IdGenerationType::AUTO_INCREMENT:
        return std::make_shared<AutoIncRowInsert>(parent, table, column,
                                                  row_ownership);

      case entry::IdGenerationType::NONE:
        return std::make_shared<RowInsert>(parent, table, row_ownership);
    }

    assert(0);
    throw std::logic_error("internal error");
  }
}

}  // namespace dv
}  // namespace database
}  // namespace mrs
