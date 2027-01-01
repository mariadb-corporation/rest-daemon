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

#include "mrs/database/json_mapper/change.h"

#include <algorithm>
#include <cstring>
#include <utility>
#include "mrs/database/json_mapper/delete.h"
#include "mrs/database/json_mapper/insert.h"
#include "mrs/database/json_mapper/select.h"
#include "mrs/database/json_mapper/update.h"
#include "mrs/http/error.h"
#include "mysqlrouter/base64.h"

namespace mrs {
namespace database {
namespace dv {

using namespace helper::json::sql;

using MySQLSession = mysqlrouter::MySQLSession;

void JsonMappingUpdater::Operation::process(JSONInputObject input) {
  JSONInputObject::MemberReference member;

  // go through PKs in the first iteration
  for (int pk_only = 1; pk_only >= 0; --pk_only) {
    for (const auto &field : table_->fields) {
      if (!field->enabled) continue;

      if (auto column = std::dynamic_pointer_cast<Column>(field)) {
        if ((static_cast<bool>(pk_only) != column->is_primary)) continue;

        if (input.has_new()) member = input.find(field->name.c_str());

        // regular object field
        if (!member.has_new()) {
          on_no_value(*column, member);
        } else {
          on_value(*column, member);
        }
      } else if (auto ref =
                     std::dynamic_pointer_cast<ForeignKeyReference>(field)) {
        if (pk_only) continue;

        if (ref->unnest) {
          if (ref->to_many) {
            // not supposed to get here because unnested 1:n are not updatable
            throw std::logic_error("internal error");
          } else {
            process_to_one(*ref, input);
          }
        } else {
          if (input.has_new()) member = input.find(field->name.c_str());

          // restd: an update leaves what is omitted as it is
          if (ref->to_many) {
            process_to_many(
                *ref, make_input_array(member, table_->table, field->name));
          } else {
            process_to_one(
                *ref, make_input_object(member, table_->table, field->name));
          }
        }
      }
    }
  }
}

void JsonMappingUpdater::Operation::append_match_condition(
    mysqlrouter::sqlstring &sql) const {
  mysqlrouter::sqlstring where;
  auto cont = add_row_owner_check(&where);

  auto pk = format_where_expr(*table_, primary_key(), row_ownership_.enabled());
  if (!pk.is_empty()) where.append_preformatted_sep(cont ? " AND " : " ", pk);

  sql.append_preformatted(where);
}

namespace {

std::string foreign_key_id(const ForeignKeyReference &fk) {
  std::string id;
  for (const auto &m : fk.column_mapping) id.append(m.second).append(",");
  return id;
}

}  // namespace

DocumentChanges::Listed DocumentChanges::find_in_lists(
    const ForeignKeyReference &fk, const PrimaryKeyColumnValues &pk) {
  if (!listed_rows_) {
    listed_rows_.emplace();
    collect_listed_rows(*root, *document, row_key(*root, *document),
                        &*listed_rows_);
    if (current_document)
      collect_listed_rows(*root, *current_document,
                          row_key(*root, *current_document),
                          &current_listed_rows_);
  }

  const auto &table = *fk.ref_table;
  const auto &rows = (*listed_rows_)[table.table_key()];
  const auto result = [&fk](const ListedRow &row) {
    return row.foreign_keys.count(foreign_key_id(fk)) > 0
               ? Listed::kSameForeignKey
               : Listed::kOtherForeignKey;
  };

  if (const auto it = rows.find(key_to_string(pk)); it != rows.end())
    return result(it->second);

  if (!has_ambiguous_key(table)) return Listed::kNowhere;

  // it may be one of those whose keys are not written as they are stored
  const auto &current = current_listed_rows_[table.table_key()];
  std::vector<const ListedRow *> candidates;
  mysqlrouter::sqlstring cases;
  for (const auto &[key, row] : rows) {
    if (current.count(key) > 0) continue;
    cases.append_preformatted_sep(" ", mysqlrouter::sqlstring("WHEN ? THEN ?")
                                           << format_where_expr(table, row.pk)
                                           << candidates.size());
    candidates.push_back(&row);
  }
  if (candidates.empty()) return Listed::kNowhere;

  mysqlrouter::sqlstring query("SELECT CASE ? END FROM !.! ! WHERE ?");
  query << cases << table.schema << table.table << table.table_alias
        << format_where_expr(table, pk);
  const auto found = session->query_one(query.str());
  if (!found || !(*found)[0]) return Listed::kNowhere;
  return result(*candidates.at(std::stoul((*found)[0])));
}

void DocumentChanges::collect_listed_rows(const Table &table,
                                          const rapidjson::Value &row,
                                          const PrimaryKeyColumnValues &pk,
                                          ListedRows *rows) {
  if (!row.IsObject()) return;

  table.foreach_field<ForeignKeyReference, bool>(
      [&](const ForeignKeyReference &ref) {
        if (!ref.enabled) return false;
        const auto &ref_table = *ref.ref_table;
        if (ref.unnest) {
          collect_listed_rows(ref_table, row, row_key(ref_table, row), rows);
          return false;
        }
        const auto m = row.FindMember(ref.name.c_str());
        if (m == row.MemberEnd()) return false;

        if (!m->value.IsArray()) {
          collect_listed_rows(ref_table, m->value, row_key(ref_table, m->value),
                              rows);
          return false;
        }
        for (const auto &elem : m->value.GetArray()) {
          const auto key = row_key(ref_table, elem, &ref, &pk);
          if (!key.empty()) {
            auto &listed = (*rows)[ref_table.table_key()][key_to_string(key)];
            listed.pk = key;
            listed.foreign_keys.insert(foreign_key_id(ref));
          }
          collect_listed_rows(ref_table, elem, key, rows);
        }
        return false;
      });
}

bool has_ambiguous_key(const Table &table) {
  const auto key = table.primary_key();
  return std::any_of(key.begin(), key.end(), [](const Column *column) {
    return column->type != entry::ColumnType::INTEGER;
  });
}

bool can_change_parent(const ForeignKeyReference &fk) {
  const auto &table = *fk.ref_table;
  return std::all_of(
      fk.column_mapping.begin(), fk.column_mapping.end(), [&](const auto &m) {
        const auto column = table.get_column(m.second);
        return column && !column->is_primary && table.with_update(*column);
      });
}

namespace {

// The values of a nested object's own fields: an unnested one shares `row`
// with its parent.
bool has_values(const Table &table, const rapidjson::Value &row) {
  return table.foreach_field<Column, bool>([&](const Column &column) {
    const auto m = row.FindMember(column.name.c_str());
    return column.enabled && m != row.MemberEnd() && !m->value.IsNull();
  });
}

// Whether `row`, with all it has nested, has no other values than `current`
bool same_values(const Table &table, const rapidjson::Value &row,
                 const rapidjson::Value &current) {
  const auto is_none = [](const rapidjson::Value &value) {
    return value.IsNull() || (value.IsObject() && value.ObjectEmpty());
  };

  return !table.foreach_field<bool>(
      [&](const Column &column) {
        if (!column.enabled) return false;
        const auto m = row.FindMember(column.name.c_str());
        if (m == row.MemberEnd()) return false;
        const auto c = current.FindMember(column.name.c_str());
        return c == current.MemberEnd()
                   ? !m->value.IsNull()
                   : !same_value(column, m->value, c->value);
      },
      [&](const ForeignKeyReference &ref) {
        if (!ref.enabled) return false;
        if (ref.unnest) return !same_values(*ref.ref_table, row, current);
        const auto m = row.FindMember(ref.name.c_str());
        if (m == row.MemberEnd()) return false;
        const auto c = current.FindMember(ref.name.c_str());
        if (c == current.MemberEnd() || is_none(c->value))
          return !is_none(m->value);
        return !same_json(m->value, c->value);
      });
}

// The foreign key's columns of the nested table and those of the parent
std::pair<mysqlrouter::sqlstring, mysqlrouter::sqlstring> link_columns(
    const Table &parent, const ForeignKeyReference &fk) {
  std::pair<mysqlrouter::sqlstring, mysqlrouter::sqlstring> columns;
  for (const auto &[parent_column, column] : fk.column_mapping) {
    columns.first.append_preformatted_sep(", ", mysqlrouter::sqlstring("!.!")
                                                    << fk.ref_table->table_alias
                                                    << column);
    columns.second.append_preformatted_sep(", ", mysqlrouter::sqlstring("!.!")
                                                     << parent.table_alias
                                                     << parent_column);
  }
  return columns;
}

std::string row_id(const Table &table, const PrimaryKeyColumnValues &pk) {
  return table.table_key() + ":" + key_to_string(pk);
}

}  // namespace

void DocumentChanges::note_change(const Table &table,
                                  const PrimaryKeyColumnValues &pk,
                                  const std::string &column,
                                  const std::string &value) {
  const auto [it, added] =
      changed_rows[row_id(table, pk)].emplace(column, value);
  if (!added && it->second != value) throw_conflicting_row(table.table);
}

void RowChangeOperation::process_to_one(const ForeignKeyReference &fk,
                                        JSONInputObject input) {
  assert(!fk.to_many);

  const auto &table = fk.ref_table;
  const bool has_old =
      input.has_old() && (fk.unnest ? has_values(*table, input.old_value())
                                    : !input.old_value().ObjectEmpty());

  // omitted child: the row has no reference, unless its own column has it; an
  // update leaves it as it is
  if (!input.has_new()) return;

  const auto &row = input.new_value();

  if (fk.unnest ? !has_values(*table, row) : input.new_empty()) {
    if (has_old || (!row_exists() && !fk.unnest)) on_referenced_row(fk, {});
    return;
  }

  if (has_old && table->has_hidden_key()) {
    // which row it is, or is meant to be, cannot be told
    if (!same_values(*table, row, input.old_value()))
      throw_ENOKEY(table->table);
    return;
  }

  auto pk = row_key(*table, row);
  if (pk.empty() && !row_exists()) pk = referenced_key(fk);

  if (pk.empty()) {
    if (!table->with_insert()) throw_missing_id(table->table);
    add_referenced_insert(fk, row, pk);
    return;
  }

  if (has_old && row_key(*table, input.old_value()) == pk) {
    add_row_update(table, pk, row, input.old_value());
    return;
  }

  bool has_unnested_1n = false;
  if (!row_exists() && !table->is_editable(has_unnested_1n)) {
    // On insert, the values of a row that cannot be changed are ignored.
    on_referenced_row(fk, pk);
    return;
  }

  // another row than before
  if (row_exists()) on_referenced_row(fk, pk);

  if (const auto *current = find_row(table, pk, nullptr)) {
    if (!row_exists()) on_referenced_row(fk, pk);
    // as it is stored: the client may have written the key in another way
    if (auto key = row_key(*table, *current); !key.empty()) pk = std::move(key);
    add_row_update(table, pk, row, *current);
  } else if (table->with_insert()) {
    add_referenced_insert(fk, row, pk);
  } else {
    throw_missing_row(table->table);
  }
}

PrimaryKeyColumnValues RowChangeOperation::referenced_key(
    const ForeignKeyReference &fk) const {
  PrimaryKeyColumnValues pk;
  for (const auto &[column, referenced_column] : fk.column_mapping) {
    const auto name = (mysqlrouter::sqlstring("!") << column).str();
    for (size_t i = 0; i < columns_.size(); ++i) {
      if (columns_[i].str() == name && values_[i].str() != "NULL")
        pk[referenced_column] = values_[i];
    }
  }
  const auto key = fk.ref_table->primary_key();
  const bool complete =
      pk.size() == fk.column_mapping.size() &&
      std::all_of(key.begin(), key.end(), [&](const Column *column) {
        return pk.count(column->column_name) > 0;
      });
  return complete ? pk : PrimaryKeyColumnValues{};
}

void RowChangeOperation::add_referenced_insert(
    const ForeignKeyReference &fk, const rapidjson::Value &row,
    const PrimaryKeyColumnValues &pk) {
  if (!pk.empty()) {
    on_referenced_row(fk, pk);

    // another object of the document may reference the same new row
    const auto [it, added] =
        changes_->new_rows.emplace(row_id(*fk.ref_table, pk), &row);
    if (!added) {
      if (!same_values(*fk.ref_table, row, *it->second))
        throw_conflicting_row(fk.ref_table->table);
      return;
    }
  }

  auto insert =
      make_row_insert(shared_from_this(), fk.ref_table, row_ownership_);
  insert->process(JSONInputObject(row));

  if (pk.empty()) {
    run_before(insert);
    pending_references_.emplace_back(&fk, insert);
  } else {
    changes_->first.push_back(insert);
  }
}

void RowChangeOperation::run_before_operations(MySQLSession *session) {
  for (const auto &op : before_) {
    op->run(session);
  }
  for (const auto &[fk, op] : pending_references_) {
    on_referenced_row(*fk, op->primary_key());
  }
  // a row must not silently be stored without its parent
  if (pending_fk_to_parent_)
    throw std::logic_error("the key of the parent row is not known");
}

const rapidjson::Value *RowChangeOperation::find_row(
    const std::shared_ptr<Table> &table, const PrimaryKeyColumnValues &pk,
    const ForeignKeyReference *new_link) {
  // the lists of a document often reference the same few rows
  const auto [it, added] =
      changes_->current_rows.try_emplace({row_id(*table, pk), new_link});
  auto &row = it->second;
  if (!added) return row.IsNull() ? nullptr : &row;

  const auto no_filter = ObjectFieldFilter::from_object(*table);
  JsonQueryBuilder builder(no_filter, row_ownership_);
  builder.process_nested_table(table);

  mysqlrouter::sqlstring query("SELECT JSON_OBJECT(?), ? FROM ? WHERE ?");
  query << builder.select_items();

  // With row ownership, a row of another user's document is not for the taking
  mysqlrouter::sqlstring may_link;
  if (row_ownership_.is_owned_table(*table)) {
    may_link = row_ownership_.owner_check_expr(table->table_alias);
  } else if (new_link && row_ownership_.enabled()) {
    for (const auto &[parent_column, column] : new_link->column_mapping) {
      may_link.append_preformatted_sep(" OR ",
                                       mysqlrouter::sqlstring("!.! IS NULL")
                                           << table->table_alias << column);
    }
    if (row_ownership_.is_owned_table(*table_)) {
      mysqlrouter::sqlstring own(" OR (?) IN (SELECT ? FROM !.! ! WHERE ?)");
      const auto [columns, parent_columns] = link_columns(*table_, *new_link);
      own << columns << parent_columns << table_->schema << table_->table
          << table_->table_alias
          << row_ownership_.owner_check_expr(table_->table_alias);
      may_link.append_preformatted(own);
    }
  } else {
    may_link = mysqlrouter::sqlstring("1");
  }
  query << may_link << builder.from_clause() << format_where_expr(*table, pk);

  if (new_link || table->with_update_any_column())
    query.append_preformatted(" FOR UPDATE");

  const auto result = changes_->session->query_one(query.str());
  if (!result || !(*result)[0]) return nullptr;

  if (!(*result)[1] || strcmp((*result)[1], "1") != 0)
    throw http::Error(HttpStatusCode::Forbidden);

  row.Parse((*result)[0]);
  unnest_row(*table, &row, row.GetAllocator());

  return &row;
}

void RowChangeOperation::add_row_update(const std::shared_ptr<Table> &table,
                                        const PrimaryKeyColumnValues &pk,
                                        const rapidjson::Value &row,
                                        const rapidjson::Value &current) {
  auto update = make_row_update(shared_from_this(), table, pk, row_ownership_);
  update->process(JSONInputObject(row, current));
  run_after(update);
}

void RowChangeOperation::add_listed_row(const ForeignKeyReference &fk,
                                        const rapidjson::Value &row) {
  const auto &table = fk.ref_table;
  auto pk = row_key(*table, row, &fk, &pk_);

  // A row whose key has the parent's in it cannot be one of another parent:
  // can_change_parent() is false for it.
  if (!pk.empty() && can_change_parent(fk)) {
    if (const auto *current = find_row(table, pk, &fk)) {
      check_link(fk, row, current);
      if (auto key = row_key(*table, *current, &fk, &pk_); !key.empty())
        pk = std::move(key);
      auto move =
          make_row_update(shared_from_this(), table, pk, row_ownership_);
      on_referencing_row(fk, move);

      if (row_exists()) {
        changes_->first.push_back(move);
      } else {
        run_after(move);
      }
      add_row_update(table, pk, row, *current);
      return;
    }
  }

  if (!table->with_insert()) {
    if (pk.empty()) throw_missing_id(table->table);
    throw_ENOINSERT(table->table);
  }

  check_link(fk, row, nullptr);

  auto insert = make_row_insert(shared_from_this(), table, row_ownership_);
  on_referencing_row(fk, insert);
  insert->process(JSONInputObject(row));
  // a `null` of the document for one of the columns does not count
  on_referencing_row(fk, insert);
  run_after(insert);
}

void RowChangeOperation::check_link(const ForeignKeyReference &fk,
                                    const rapidjson::Value &row,
                                    const rapidjson::Value *current) const {
  for (const auto &[parent_column, column_name] : fk.column_mapping) {
    const auto column = fk.ref_table->get_column(column_name);
    if (!column || !column->enabled) continue;
    const auto m = row.FindMember(column->name.c_str());
    if (m == row.MemberEnd()) continue;

    if (current) {
      const auto c = current->FindMember(column->name.c_str());
      if (c != current->MemberEnd() && same_value(*column, m->value, c->value))
        continue;
    } else if (m->value.IsNull()) {
      continue;
    }

    const auto parent = pk_.find(parent_column);
    // the key of a new parent is not known yet, and is set when it is
    if (!current && (parent == pk_.end() || parent->second.str() == "NULL"))
      continue;
    if (parent == pk_.end() ||
        parent->second.str() != column_value(*column, m->value).str())
      throw_mismatching_id(fk.ref_table->table, column_name);
  }
}

void RowChangeOperation::delete_rows_referencing_this(
    const ForeignKeyReference &fk, std::vector<PrimaryKeyColumnValues> rows) {
  if (!fk.ref_table->with_delete()) {
    if (!can_change_parent(fk)) throw_ENODELETE(fk.ref_table->table);
    unlink_rows_referencing_this(fk, std::move(rows));
    return;
  }

  auto deletion = std::make_shared<RowDeleteReferencing>(
      shared_from_this(), fk, std::move(rows), row_ownership_);

  // adds the rows that reference these
  deletion->process({});

  // must run before new rows are added
  run_before(deletion);
}

void RowChangeOperation::unlink_rows_referencing_this(
    const ForeignKeyReference &fk, std::vector<PrimaryKeyColumnValues> rows) {
  // must run before new rows are added
  run_before(std::make_shared<RowUnlinkReferencing>(
      shared_from_this(), fk, std::move(rows), row_ownership_));
}

mysqlrouter::sqlstring referencing_rows_condition(
    const JsonMappingUpdater::Operation &parent, const ForeignKeyReference &fk,
    const std::vector<PrimaryKeyColumnValues> &rows) {
  const auto &table = *fk.ref_table;
  const auto &parent_table = *parent.table();
  const auto [columns, parent_columns] = link_columns(parent_table, fk);

  // IN rather than EXISTS: the server makes it a join on the foreign key
  mysqlrouter::sqlstring sql("(?) IN (SELECT ? FROM !.! ! WHERE ");
  sql << columns << parent_columns << parent_table.schema << parent_table.table
      << parent_table.table_alias;
  parent.append_match_condition(sql);
  sql.append_preformatted(")");

  // the nested table may be the one that has an owner
  const auto &ownership = parent.row_ownership_;
  if (ownership.is_owned_table(table)) {
    sql.append_preformatted(" AND ");
    sql.append_preformatted(ownership.owner_check_expr(table.table_alias));
  }

  if (!rows.empty()) {
    mysqlrouter::sqlstring keys;
    for (const auto &pk : rows)
      keys.append_preformatted_sep(") OR (", format_where_expr(table, pk));
    sql.append_preformatted(" AND ((");
    sql.append_preformatted(keys);
    sql.append_preformatted("))");
  }
  return sql;
}

void RowChangeOperation::on_value(
    const Column &column, const JSONInputObject::MemberReference &value) {
  mysqlrouter::sqlstring tmp("?");

  if (value.new_value().IsNull()) {
    tmp << value.new_value();
  } else if (column.type == entry::ColumnType::JSON ||
             column.type == entry::ColumnType::GEOMETRY ||
             column.type == entry::ColumnType::VECTOR) {
    tmp << helper::json::to_string(value.new_value());
  } else if (column.type == entry::ColumnType::BINARY &&
             value.new_value().IsString()) {
    // restd: MySQL's FROM_BASE64 yields NULL for malformed base64, which is
    // what the MySQL REST Service stored; MariaDB's raises 1958 in strict
    // mode, so the value is checked here and NULL stored, as before
    try {
      Base64::decode(value.new_value().GetString());
      tmp << (mysqlrouter::sqlstring("FROM_BASE64(?)")
              << value.new_value().GetString());
    } catch (const std::exception &) {
      tmp = mysqlrouter::sqlstring("NULL");
    }
  } else if (column.type == entry::ColumnType::STRING ||
             (column.type == entry::ColumnType::INTEGER &&
              value.new_value().IsString())) {
    tmp = column_value(column, value.new_value());
  } else if (value.new_value().IsBool()) {
    tmp << value.new_value().GetBool();
  } else {
    tmp << value.new_value();
  }

  on_value(column, tmp);
}

void RowChangeOperation::on_value(const Column &column,
                                  const mysqlrouter::sqlstring &value) {
  if (row_ownership_.is_owner_id(*table_, column)) {
    if (column.is_primary)
      pk_[column.column_name] = row_ownership_.owner_user_id();
    return;
  }

  set_column_value(column, value);
}

void RowChangeOperation::on_no_value(const Column &column,
                                     const JSONInputObject::MemberReference &) {
  if (row_ownership_.is_owner_id(*table_, column)) {
    if (column.is_primary)
      pk_[column.column_name] = row_ownership_.owner_user_id();
    return;
  }
}

// FK reference from this table to the PK of another table
void RowChangeOperation::on_referenced_row(
    const ForeignKeyReference &fk,
    const std::optional<PrimaryKeyColumnValues> &child_pk) {
  assert(!fk.to_many);

  for (const auto &[column_name, child_column] : fk.column_mapping) {
    const auto column = table_->get_column(column_name);

    if (!child_pk.has_value()) {
      on_value(*column, mysqlrouter::sqlstring("NULL"));
      continue;
    }

    const auto it = child_pk->find(child_column);
    if (it == child_pk->end()) {
      // probably invalid metadata
      throw std::runtime_error(
          "Error processing primary key of referenced object (column " +
          child_column + ")");
    }
    on_value(*column, it->second);
  }
}

// FK reference from another table to the PK of this
void RowChangeOperation::on_referencing_row(
    const ForeignKeyReference &fk, std::shared_ptr<RowChangeOperation> ref_op) {
  assert(fk.to_many);

  ref_op->pending_fk_to_parent_ = &fk;
  ref_op->on_parent_pk_resolved(pk_);
}

void RowChangeOperation::on_parent_pk_resolved(
    const PrimaryKeyColumnValues &parent_pk) {
  if (!pending_fk_to_parent_) return;

  const auto &parent_table = *parent()->table();
  const auto key = parent_table.primary_key();
  // a part of the parent's key may still be missing
  if (!std::all_of(key.begin(), key.end(), [&](const Column *column) {
        return is_known(parent_pk, column->column_name);
      }))
    return;

  for (const auto &[parent_column, column] :
       pending_fk_to_parent_->column_mapping) {
    mysqlrouter::sqlstring value;
    if (const auto it = parent_pk.find(parent_column); it != parent_pk.end()) {
      value = it->second;
    } else {
      // the foreign key references another unique key of the parent
      value = mysqlrouter::sqlstring("(SELECT !.! FROM !.! ! WHERE ?)");
      value << parent_table.table_alias << parent_column << parent_table.schema
            << parent_table.table << parent_table.table_alias
            << format_where_expr(parent_table, parent_pk);
    }
    set_column_sql_value(*table_->get_column(column), value);
  }
  pending_fk_to_parent_ = nullptr;

  // the parent's key may be a part of this row's
  for (const auto &op : after_) op->on_parent_pk_resolved(pk_);
}

void RowChangeOperation::set_column_sql_value(
    const Column &column, const mysqlrouter::sqlstring &value) {
  mysqlrouter::sqlstring tmp("!");
  tmp << column.column_name;
  if (auto it =
          std::find_if(columns_.begin(), columns_.end(),
                       [tmp](const auto &c) { return c.str() == tmp.str(); });
      it != columns_.end()) {
    size_t index = it - columns_.begin();
    columns_[index] = std::move(tmp);
    values_[index] = value;

    not_updatable_[index] =
        (column.is_primary || row_ownership_.is_owner_id(*table_, column));
  } else {
    columns_.emplace_back(std::move(tmp));
    values_.push_back(value);

    not_updatable_.push_back(column.is_primary ||
                             row_ownership_.is_owner_id(*table_, column));
  }

  if (column.is_primary) {
    pk_[column.column_name] = value;
  }
}

void RowChangeOperation::set_column_value(const Column &column,
                                          const mysqlrouter::sqlstring &value) {
  if (value.str() == "NULL") {
    set_column_sql_value(column, value);
  } else if (column.type == entry::ColumnType::BINARY) {
    set_column_sql_value(column, value);
  } else if (column.type == entry::ColumnType::GEOMETRY) {
    // restd: no SRID argument
    set_column_sql_value(
        column, mysqlrouter::sqlstring("ST_GeomFromGeoJSON(?)") << value);
  } else if (column.type == entry::ColumnType::VECTOR) {
    set_column_sql_value(
        column, mysqlrouter::sqlstring("VEC_FromText(?)") << value);
  } else {
    set_column_sql_value(column, value);
  }
}

}  // namespace dv
}  // namespace database
}  // namespace mrs
