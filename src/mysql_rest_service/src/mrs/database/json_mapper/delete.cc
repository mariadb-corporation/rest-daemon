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

#include "mrs/database/json_mapper/delete.h"

#include "mrs/database/json_mapper/errors.h"
#include "mrs/http/error.h"

namespace mrs {
namespace database {
namespace dv {

//
// There are 3 cases for delete:
// 1 - delete root object by pk
// 2 - delete multiple root objects matched by filter
// 3 - keep root object but delete one or more elements of a nested 1:n list
//
// Note that delete is not supported for 1:1 nested objects
//
// - Each nested list becomes a DELETE of its own, which runs before the one
// of its parent rows and finds its rows through them, up to the root object
// (cases 1 and 2) or to the list that had objects removed (case 3)
//
// Notes:
// - All deletes cascade through nested lists, but not to nested 1:1 objects,
// which others may reference as well

RowDeleteBase::RowDeleteBase(std::shared_ptr<Operation> parent,
                             std::shared_ptr<Table> table,
                             const ObjectRowOwnership &row_ownership)
    : RowChangeOperation(parent, table, row_ownership) {}

RowDeleteBase::RowDeleteBase(std::shared_ptr<Operation> parent,
                             std::shared_ptr<Table> table,
                             const PrimaryKeyColumnValues &pk_values,
                             const ObjectRowOwnership &row_ownership)
    : RowChangeOperation(parent, table, pk_values, row_ownership) {}

void RowDeleteBase::process_to_many(const ForeignKeyReference &ref,
                                    JSONInputArray) {
  // Deletes the rows referencing the parent, and what references them, or
  // sets their foreign keys to NULL. Neither allowed: rows that are there
  // keep the parent from being deleted.
  const bool deletable = ref.ref_table->with_delete() || can_change_parent(ref);
  if (deletable) delete_rows_referencing_this(ref);

  // those of other users stay
  if (!deletable || row_ownership_.is_owned_table(*ref.ref_table))
    has_undeletable_fks_ = true;
}

void RowDeleteBase::process_to_one(const ForeignKeyReference &,
                                   JSONInputObject) {
  // no-op
}

void RowDeleteBase::run(MySQLSession *session) {
  run_before_operations(session);

  query_ = delete_sql();

  try {
    execute(session);
  } catch (const MySQLSession::Error &e) {
    // if a FK constraint fails and there was a 1:n child list that was not
    // deletable, we assume constraint errors are because of those
    if (e.code() == ER_ROW_IS_REFERENCED_2 && has_undeletable_fks_) {
      throw_ENODELETE();
    }
    throw;
  }

  check_deleted();
}

// restd: one form for all. MariaDB has no aliases in a multi-table DELETE
// unless a default database is set, which the service's sessions have not.
mysqlrouter::sqlstring RowDeleteBase::delete_sql() const {
  mysqlrouter::sqlstring sql("DELETE FROM !.! ! WHERE ");

  sql << table_->schema << table_->table << table_->table_alias;
  append_match_condition(sql);

  return sql;
}

void RowDeleteBase::process(JSONInputObject input) {
  if (!table_->with_delete()) throw_ENODELETE(table_->table);

  RowChangeOperation::process(std::move(input));
}

void RowDeleteMany::append_match_condition(mysqlrouter::sqlstring &sql) const {
  mysqlrouter::sqlstring where;
  auto cont = add_row_owner_check(&where);
  where.append_preformatted_sep(cont ? " AND " : " ", filter_);
  sql.append_preformatted(where);
}

void RowDeleteReferencing::check_deleted() const {
  // the rows were in the document: what is left belongs to another user
  if (row_ownership_.is_owned_table(*table_) && affected_ < rows_.size())
    throw http::Error(HttpStatusCode::Forbidden);
}

void RowDeleteReferencing::append_match_condition(
    mysqlrouter::sqlstring &sql) const {
  sql.append_preformatted(referencing_rows_condition(*parent(), fk_, rows_));
}

}  // namespace dv
}  // namespace database
}  // namespace mrs
