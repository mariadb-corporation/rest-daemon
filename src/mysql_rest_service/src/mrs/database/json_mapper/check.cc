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

#include "mrs/database/json_mapper/check.h"
#include <algorithm>
#include "helper/json/rapid_json_to_text.h"
#include "helper/json/to_sqlstring.h"

namespace mrs {
namespace database {
namespace dv {

using namespace helper::json::sql;

void Check::process(JSONInputObject input) {
  // the fields of an unnested object are among those of its parent
  if (!unnested_) {
    for (const auto &m : input.new_object()) {
      if (strcmp(m.name.GetString(), "_metadata") != 0 &&
          strcmp(m.name.GetString(), "links") != 0)
        invalid_fields_->insert(m.name.GetString());
    }
  }

  // a nested row without its generated key is a new one
  is_new_row_ =
      is_nested_ && !unnested_ &&
      table_->foreach_field<Column, bool>([this, &input](const Column &column) {
        return column.is_auto_generated_id() && !is_linked(column) &&
               !input.find(column.name.c_str()).has_new();
      });

  has_unnested_pk_ = false;
  if (unnested_) {
    // if PK of an unnested object is present, we assume the object is specified
    has_unnested_pk_ = true;
    table_->foreach_field<Column, bool>([this, input](const Column &column) {
      if (column.is_primary) {
        if (!input.find(column.name.c_str()).has_new())
          has_unnested_pk_ = false;
      }
      return false;
    });
  }

  Operation::process(std::move(input));

  if (!invalid_fields_->empty() && !unnested_) {
    throw_invalid_field(table_->table, *invalid_fields_->begin());
  }
}

bool Check::is_linked(const Column &column) const {
  return link_ && std::any_of(link_->column_mapping.begin(),
                              link_->column_mapping.end(), [&](const auto &m) {
                                return m.second == column.column_name;
                              });
}

void Check::on_value(const Column &column,
                     const JSONInputObject::MemberReference &value) {
  invalid_fields_->erase(column.name);

  if (column.is_primary) {
    pk_[column.column_name] = column_value(column, value.new_value());
  }
}

void Check::on_no_value(const Column &column,
                        const JSONInputObject::MemberReference &) {
  if (column.is_primary) {
    // PK is optional if this is an unnested 1:1 object, and if the row has it
    // from the one it is nested in
    if (!unnested_ && !is_linked(column)) {
      if (!row_ownership_.is_owner_id(*table_, column)) {
        if (for_update_) {
          if (!table_->with_insert()) {
            throw_missing_id(table_->table);
          }
        } else {  // for insert
          if (!column.is_auto_generated_id() || !table_->with_insert()) {
            throw_missing_id(table_->table);
          }
        }
      }
    }
  } else {
    // in an INSERT, all non-PK fields are optional
    if (!for_update_ || is_new_row_) return;

    if (!row_ownership_.is_owner_id(*table_, column) &&
        table_->with_check(column) && (!unnested_ || has_unnested_pk_)) {
      throw_missing_field(table_->table, column.name);
    }
  }
}

void Check::check_same_key(const ForeignKeyReference &ref,
                           const PrimaryKeyColumnValues &ref_pk) const {
  for (const auto &[column, ref_column] : ref.column_mapping) {
    const auto value = pk_.find(column);
    const auto ref_value = ref_pk.find(ref_column);

    if (value != pk_.end() && ref_value != ref_pk.end() &&
        value->second != ref_value->second)
      throw_mismatching_id(ref.ref_table->table, ref_column);
  }
}

void Check::process_to_many(const ForeignKeyReference &ref,
                            JSONInputArray input) {
  invalid_fields_->erase(ref.name);

  if (!input.has_new() || input.new_empty()) return;

  std::set<std::string> keys;
  PrimaryKeyColumnValues any;  // the key of this row is the same for all
  for (const auto &col : ref.column_mapping)
    any[col.first] = mysqlrouter::sqlstring("DEFAULT");

  for (const auto &elem : input.new_array()) {
    Check check(ref.ref_table, row_ownership_, for_update_,
                ref.unnest ? invalid_fields_ : nullptr, ref.unnest);
    check.link_ = &ref;
    check.is_nested_ = true;

    check.process(make_input_object(elem, ref.ref_table->table));

    // check for duplicate keys
    const auto row_pk = row_key(*ref.ref_table, elem, &ref, &any);
    if (!row_pk.empty()) {
      const auto key = key_to_string(row_pk);
      if (keys.count(key) > 0) throw_duplicate_key(table_->table, ref.name);
      keys.insert(key);
    }

    // ensure PK = ref.FK in joins where FK is included because it's part of PK
    check_same_key(ref, check.primary_key());
  }
}

void Check::process_to_one(const ForeignKeyReference &ref,
                           JSONInputObject input) {
  invalid_fields_->erase(ref.name);

  if (!input.has_new() || input.new_empty()) return;

  Check check(ref.ref_table, row_ownership_, for_update_,
              ref.unnest ? invalid_fields_ : nullptr, ref.unnest);
  check.is_nested_ = true;
  check.process(input);

  // ensure FK = ref.PK in joins where FK is included because it's part of PK
  check_same_key(ref, check.primary_key());
}

}  // namespace dv
}  // namespace database
}  // namespace mrs