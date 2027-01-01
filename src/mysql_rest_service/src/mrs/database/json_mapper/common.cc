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

#include "mrs/database/json_mapper/common.h"
#include <algorithm>
#include <cctype>
#include <map>
#include <string_view>
#include "mrs/interface/rest_error.h"
#include "mysql/harness/string_utils.h"
#include "mysqlrouter/base64.h"

namespace mrs {
namespace database {
namespace dv {

using interface::RestError;

mysqlrouter::sqlstring join_sqlstrings(
    const std::vector<mysqlrouter::sqlstring> &strings,
    const std::string &sep) {
  mysqlrouter::sqlstring str;
  for (const auto &s : strings) {
    str.append_preformatted_sep(sep, s);
  }
  return str;
}

namespace {

bool is_integer_text(const rapidjson::Value &value) {
  if (!value.IsString()) return false;
  std::string_view text(value.GetString(), value.GetStringLength());
  const bool negative = text.starts_with('-');
  if (negative) text.remove_prefix(1);
  // no leading zeros: one value has one text
  return !text.empty() && text.size() <= 20 &&
         (text[0] != '0' || (text.size() == 1 && !negative)) &&
         std::all_of(text.begin(), text.end(),
                     [](unsigned char c) { return std::isdigit(c) != 0; });
}

}  // namespace

mysqlrouter::sqlstring column_value(const Column &column,
                                    const rapidjson::Value &value) {
  mysqlrouter::sqlstring result("?");
  if (column.type == entry::ColumnType::STRING && value.IsBool())
    result << (value.GetBool() ? "1" : "0");  // as it was stored before
  else if (column.type == entry::ColumnType::STRING && value.IsNumber())
    result << helper::json::to_string(value);
  else if (column.type == entry::ColumnType::INTEGER && is_integer_text(value))
    result = mysqlrouter::sqlstring(value.GetString());
  else
    result << value;
  return result;
}

bool is_known(const PrimaryKeyColumnValues &pk, const std::string &column) {
  const auto it = pk.find(column);
  return it != pk.end() && it->second.str() != "NULL";
}

PrimaryKeyColumnValues row_key(const Table &table,
                               const rapidjson::Value &value,
                               const ForeignKeyReference *link,
                               const PrimaryKeyColumnValues *parent_pk) {
  PrimaryKeyColumnValues pk;
  if (!value.IsObject()) return pk;

  const auto from_parent = [&](const Column &column) {
    if (!link || !parent_pk) return false;
    for (const auto &[parent_column, child_column] : link->column_mapping) {
      if (child_column == column.column_name &&
          is_known(*parent_pk, parent_column)) {
        pk[column.column_name] = parent_pk->at(parent_column);
        return true;
      }
    }
    return false;
  };

  const auto from_nested_object = [&](const Column &column) {
    return table.foreach_field<ForeignKeyReference, bool>(
        [&](const ForeignKeyReference &ref) {
          if (ref.to_many || !ref.enabled) return false;
          const auto mapped = std::find_if(
              ref.column_mapping.begin(), ref.column_mapping.end(),
              [&](const auto &m) { return m.first == column.column_name; });
          if (mapped == ref.column_mapping.end()) return false;

          const rapidjson::Value *nested = &value;
          if (!ref.unnest) {
            const auto m = value.FindMember(ref.name.c_str());
            if (m == value.MemberEnd()) return false;
            nested = &m->value;
          }
          const auto nested_pk = row_key(*ref.ref_table, *nested);
          const auto it = nested_pk.find(mapped->second);
          if (it == nested_pk.end()) return false;
          pk[column.column_name] = it->second;
          return true;
        });
  };

  const bool incomplete =
      table.foreach_field<Column, bool>([&](const Column &column) {
        if (!column.is_primary) return false;
        if (column.enabled) {
          const auto m = value.FindMember(column.name.c_str());
          if (m != value.MemberEnd() && !m->value.IsNull()) {
            mysqlrouter::sqlstring key("?");
            if (column.type == entry::ColumnType::BINARY && m->value.IsString())
              key << Base64::decode(m->value.GetString());
            else
              key = column_value(column, m->value);
            pk[column.column_name] = std::move(key);
            return false;
          }
        }
        return !from_parent(column) && !from_nested_object(column);
      });

  if (incomplete) return {};
  return pk;
}

bool same_json(const rapidjson::Value &a, const rapidjson::Value &b) {
  if (a.IsArray() && b.IsArray()) {
    return std::equal(a.Begin(), a.End(), b.Begin(), b.End(), same_json);
  }
  if (!a.IsObject() || !b.IsObject()) return a == b;
  if (a.MemberCount() != b.MemberCount()) return false;

  std::map<std::string_view, const rapidjson::Value *> members;
  for (const auto &m : b.GetObject())
    members.emplace(
        std::string_view(m.name.GetString(), m.name.GetStringLength()),
        &m.value);
  // objects with a member that is there twice differ: which one counts?
  if (members.size() != b.MemberCount()) return false;

  return std::all_of(a.MemberBegin(), a.MemberEnd(), [&](const auto &m) {
    const auto it = members.find(
        std::string_view(m.name.GetString(), m.name.GetStringLength()));
    if (it == members.end() || !same_json(m.value, *it->second)) return false;
    members.erase(it);
    return true;
  });
}

bool same_value(const Column &column, const rapidjson::Value &a,
                const rapidjson::Value &b) {
  if (column.type == entry::ColumnType::INTEGER && a.IsString() != b.IsString())
    return column_value(column, a).str() == column_value(column, b).str();
  return same_json(a, b);
}

bool is_date_and_time(const std::string &datatype) {
  const auto type = mysql_harness::make_lower(datatype);
  return type.starts_with("timestamp") || type.starts_with("datetime");
}

std::string key_to_string(const PrimaryKeyColumnValues &pk) {
  std::string key;
  for (const auto &[column, value] : pk)
    key.append(column).append("=").append(value.str()).append(",");
  return key;
}

void unnest_row(const Table &table, rapidjson::Value *row,
                rapidjson::Document::AllocatorType &allocator) {
  if (!row->IsObject()) return;

  for (const auto &field : table.fields) {
    const auto *ref = dynamic_cast<const ForeignKeyReference *>(field.get());
    if (!ref || !ref->enabled) continue;
    auto m = row->FindMember(ref->name.c_str());
    if (m == row->MemberEnd()) continue;

    if (m->value.IsArray()) {
      for (auto &elem : m->value.GetArray())
        unnest_row(*ref->ref_table, &elem, allocator);
    } else {
      unnest_row(*ref->ref_table, &m->value, allocator);
    }

    if (ref->unnest && m->value.IsObject()) {
      rapidjson::Value nested(std::move(m->value));
      row->RemoveMember(m);
      for (auto &member : nested.GetObject())
        row->AddMember(member.name, member.value, allocator);
    }
  }
}

void validate_primary_key_values(const entry::JsonMapping &view,
                                 const ObjectRowOwnership &row_ownership,
                                 PrimaryKeyColumnValues &pk_values) {
  auto pk_cols = view.primary_key();

  for (const auto &col : pk_cols) {
    if (pk_values.find(col->column_name) == pk_values.end()) {
      if (!row_ownership.is_owner_id(view, *col))
        throw RestError("Missing primary key column value for " +
                        col->column_name);
      else
        pk_values[col->column_name] = row_ownership.owner_user_id();
    }
  }

  if (std::any_of(pk_values.begin(), pk_values.end(), [pk_cols](const auto &c) {
        return std::find_if(pk_cols.begin(), pk_cols.end(),
                            [c](const auto &col) {
                              return c.first == col->column_name;
                            }) == pk_cols.end();
      })) {
    throw RestError("Invalid primary key column");
  }
}

}  // namespace dv
}  // namespace database
}  // namespace mrs
