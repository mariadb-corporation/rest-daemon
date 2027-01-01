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

#include "mrs/database/json_mapper/json_input.h"
#include "mrs/database/json_mapper/errors.h"

namespace mrs {
namespace database {
namespace dv {

JSONInputObject make_input_object(const rapidjson::Value &element,
                                  const std::string &table) {
  if (!element.IsObject()) throw_invalid_type(table, "");

  return JSONInputObject(element);
}

JSONInputArray make_input_array(const JSONInputObject::MemberReference &ref,
                                const std::string &table,
                                const std::string &field) {
  if (!ref.has_new()) return JSONInputArray();

  if (!ref.new_value().IsArray() ||
      (ref.has_old() && !ref.old_value().IsArray()))
    throw_invalid_type(table, field);

  if (ref.has_old()) return JSONInputArray(ref.new_value(), ref.old_value());
  return JSONInputArray(ref.new_value());
}

JSONInputObject make_input_object(const JSONInputObject::MemberReference &ref,
                                  const std::string &table,
                                  const std::string &field) {
  if (!ref.has_new()) return JSONInputObject();

  // restd: null stands for no object, as {} does
  if (ref.new_value().IsNull()) {
    static const rapidjson::Value k_empty(rapidjson::kObjectType);
    if (ref.has_old() && ref.old_value().IsObject())
      return JSONInputObject(k_empty, ref.old_value());
    return JSONInputObject(k_empty);
  }

  if (!ref.new_value().IsObject() ||
      (ref.has_old() && !ref.old_value().IsObject()))
    throw_invalid_type(table, field);

  if (ref.has_old()) return JSONInputObject(ref.new_value(), ref.old_value());
  return JSONInputObject(ref.new_value());
}

}  // namespace dv
}  // namespace database
}  // namespace mrs
