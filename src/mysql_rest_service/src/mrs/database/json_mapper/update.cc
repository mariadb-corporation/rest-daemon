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

#include "mrs/database/json_mapper/update.h"
#include "mrs/database/json_mapper/errors.h"
#include "mrs/database/json_mapper/select.h"
#include "mrs/http/error.h"

namespace mrs {
namespace database {
namespace dv {

RowUpdate::RowUpdate(std::shared_ptr<JsonMappingUpdater::Operation> parent,
                     std::shared_ptr<Table> table,
                     const PrimaryKeyColumnValues &pk,
                     const ObjectRowOwnership &row_ownership)
    : RowChangeOperation(parent, table, pk, row_ownership) {
  assert(!pk.empty() || row_ownership.enabled());
}

void RowUpdate::run(MySQLSession *session) {
  run_before_operations(session);

  query_ = update_sql();

  if (!query_.is_empty()) {
    execute(session);

    // The sessions count the rows found, not those changed. The row was there
    // when it was read, unless it is one of another user.
    if (affected_ == 0) {
      if (row_ownership_.is_owned_table(*table_))
        throw http::Error(HttpStatusCode::Forbidden);
      throw_missing_row(table_->table);
    }
  }

  for (const auto &op : after_) {
    op->run(session);
  }
}

void RowUpdate::process_to_many(const ForeignKeyReference &fk,
                                JSONInputArray input) {
  assert(fk.to_many);

  // - an omitted list is left as it is
  // - unchanged elements produce no actions nor errors
  // - removed elements are deleted, or unlinked if the view keeps them
  // - new elements are inserted, or linked if their row exists
  if (!input.has_new() || !input.has_old()) return;

  const auto &table = fk.ref_table;

  std::map<std::string,
           std::pair<PrimaryKeyColumnValues, const rapidjson::Value *>>
      current_rows;
  for (const auto &row : input.old_array()) {
    auto pk = row_key(*table, row, &fk, &pk_);
    if (pk.empty()) {
      // which row an element is cannot be told
      if (!same_json(input.new_value(), input.old_value()))
        throw_ENOKEY(table->table);
      return;
    }
    auto key = key_to_string(pk);
    current_rows.try_emplace(std::move(key), std::move(pk), &row);
  }

  for (const auto &row : input.new_array()) {
    const auto pk = row_key(*table, row, &fk, &pk_);
    auto current = current_rows.find(key_to_string(pk));

    if (current == current_rows.end() && !current_rows.empty() && !pk.empty() &&
        has_ambiguous_key(*table)) {
      // the key of a current row may be written in another way
      if (const auto *stored =
              find_row(table, pk, can_change_parent(fk) ? &fk : nullptr))
        current = current_rows.find(
            key_to_string(row_key(*table, *stored, &fk, &pk_)));
    }

    if (current == current_rows.end()) {
      add_listed_row(fk, row);
    } else {
      check_link(fk, row, current->second.second);
      add_row_update(table, current->second.first, row,
                     *current->second.second);
      current_rows.erase(current);
    }
  }

  std::vector<PrimaryKeyColumnValues> removed;
  std::vector<PrimaryKeyColumnValues> unlinked;
  for (auto &[key, row] : current_rows) {
    switch (changes_->find_in_lists(fk, row.first)) {
      case DocumentChanges::Listed::kNowhere:
        removed.push_back(std::move(row.first));
        break;
      case DocumentChanges::Listed::kOtherForeignKey:
        unlinked.push_back(std::move(row.first));
        break;
      case DocumentChanges::Listed::kSameForeignKey:
        break;  // the other list sets it
    }
  }
  if (!removed.empty()) delete_rows_referencing_this(fk, std::move(removed));
  if (!unlinked.empty()) {
    if (!can_change_parent(fk)) throw_ENOUPDATE(table->table);
    unlink_rows_referencing_this(fk, std::move(unlinked));
  }
}

void RowUpdate::on_value(const Column &column,
                         const JSONInputObject::MemberReference &value) {
  const bool unchanged =
      value.has_old() &&
      same_value(column, value.new_value(), value.old_value());

  if (column.is_primary) {
    // a nested row was found by its key
    if (unchanged || !is_root()) return;
    if (!table_->with_update(column)) throw_immutable_id(table_->table);
  } else if (unchanged) {
    if (is_date_and_time(column.datatype) && table_->with_update(column))
      kept_columns_.push_back(column.column_name);
    return;
  }
  RowChangeOperation::on_value(column, value);
}

void RowUpdate::on_value(const Column &column,
                         const mysqlrouter::sqlstring &value) {
  if (column.is_primary) {
    if (!is_root()) {
      RowChangeOperation::on_value(column, value);
      return;
    }
    const auto &pk = primary_key();
    if (auto it = pk.find(column.column_name);
        it != pk.end() && it->second.str() != value.str()) {
      throw_immutable_id(table_->table);
    }
    return;
  }

  if (!table_->with_update(column))
    throw_ENOUPDATE(table_->table,
                    column.with_update.has_value() ? column.name : "");

  changes_->note_change(*table_, pk_, column.column_name, value.str());

  RowChangeOperation::on_value(column, value);
}

void RowUpdate::on_no_value(const Column &column,
                            const JSONInputObject::MemberReference &input) {
  // the key of a nested row may come from what the row references
  if (column.is_primary && !column.is_row_owner && is_root()) {
    throw_immutable_id(table_->table);
  }
  RowChangeOperation::on_no_value(column, input);
}

mysqlrouter::sqlstring RowUpdate::update_sql() const {
  mysqlrouter::sqlstring set;
  for (size_t i = 0; i < columns_.size(); ++i) {
    if (not_updatable_[i]) continue;
    set.append_preformatted_sep(", ", mysqlrouter::sqlstring("!.?=?")
                                          << table_->table_alias << columns_[i]
                                          << values_[i]);
  }
  if (set.is_empty()) return {};

  for (const auto &column : kept_columns_) {
    set.append_preformatted_sep(", ", mysqlrouter::sqlstring("!.!=!.!")
                                          << table_->table_alias << column
                                          << table_->table_alias << column);
  }

  mysqlrouter::sqlstring sql{"UPDATE !.! ! SET ? WHERE "};
  sql << table_->schema << table_->table << table_->table_alias << set;
  append_match_condition(sql);

  return sql;
}

void RowUnlinkReferencing::run(MySQLSession *session) {
  mysqlrouter::sqlstring set;
  for (const auto &[parent_column, column] : fk_.column_mapping) {
    set.append_preformatted_sep(", ", mysqlrouter::sqlstring("!.!=NULL")
                                          << table_->table_alias << column);
  }

  query_ = mysqlrouter::sqlstring("UPDATE !.! ! SET ? WHERE ?");
  query_ << table_->schema << table_->table << table_->table_alias << set
         << referencing_rows_condition(*parent(), fk_, rows_);

  try {
    execute(session);
    // the rows were in the document: what is left belongs to another user
    if (row_ownership_.is_owned_table(*table_) && affected_ < rows_.size())
      throw http::Error(HttpStatusCode::Forbidden);
  } catch (const MySQLSession::Error &e) {
    // a row that cannot be without a parent would have to be deleted
    if (e.code() == ER_BAD_NULL_ERROR) throw_ENODELETE(table_->table);
    throw;
  }
}

std::shared_ptr<RowUpdate> make_row_update(
    std::shared_ptr<JsonMappingUpdater::Operation> parent,
    std::shared_ptr<Table> table, const PrimaryKeyColumnValues &pk,
    const ObjectRowOwnership &row_ownership) {
  return std::make_shared<RowUpdate>(parent, table, pk, row_ownership);
}

}  // namespace dv
}  // namespace database
}  // namespace mrs
