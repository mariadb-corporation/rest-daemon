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

#ifndef ROUTER_SRC_MYSQL_REST_SERVICE_INCLUDE_MRS_DATABASE_JSON_MAPPER_VIEW_JSON_INPUT_H_
#define ROUTER_SRC_MYSQL_REST_SERVICE_INCLUDE_MRS_DATABASE_JSON_MAPPER_VIEW_JSON_INPUT_H_

#ifdef RAPIDJSON_NO_SIZETYPEDEFINE
#include "my_rapidjson_size_t.h"
#endif

#include <rapidjson/document.h>

#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace mrs {
namespace database {
namespace dv {

class JSONInputObject {
 public:
  struct MemberReference {
    MemberReference() {}

    // Callers check has_new() and has_old() first.
    // NOLINTBEGIN(bugprone-unchecked-optional-access)
    const rapidjson::Value &new_value() const { return (*new_)->value; }
    const rapidjson::Value &old_value() const { return (*old_)->value; }
    // NOLINTEND(bugprone-unchecked-optional-access)

    bool has_new() const {
      return new_.has_value() &&
             *new_ != rapidjson::Value::ConstMemberIterator();
    }

    bool has_old() const {
      return old_.has_value() &&
             *old_ != rapidjson::Value::ConstMemberIterator();
    }

   private:
    friend class JSONInputObject;

    explicit MemberReference(rapidjson::Value::ConstMemberIterator anew)
        : new_(std::move(anew)) {}

    MemberReference(rapidjson::Value::ConstMemberIterator anew,
                    rapidjson::Value::ConstMemberIterator aold)
        : new_(std::move(anew)), old_(std::move(aold)) {}

    std::optional<rapidjson::Value::ConstMemberIterator> new_;
    std::optional<rapidjson::Value::ConstMemberIterator> old_;
  };

  JSONInputObject() {}

  explicit JSONInputObject(const rapidjson::Value &value)
      : new_value_(&value) {}

  JSONInputObject(const rapidjson::Value &value,
                  const rapidjson::Value &old_value)
      : new_value_(&value), old_value_(&old_value) {}

  template <typename S>
  MemberReference find(const S &name) const {
    if (!has_new()) return {};

    auto new_m = new_value_->FindMember(name);
    if (old_value_) {
      auto old_m = old_value_->FindMember(name);

      return MemberReference(new_m != new_value_->MemberEnd()
                                 ? new_m
                                 : rapidjson::Value::ConstMemberIterator(),
                             old_m != old_value_->MemberEnd()
                                 ? old_m
                                 : rapidjson::Value::ConstMemberIterator());
    } else {
      return MemberReference(new_m != new_value_->MemberEnd()
                                 ? new_m
                                 : rapidjson::Value::ConstMemberIterator());
    }
  }

  bool has_new() const { return new_value_ != nullptr; }
  bool has_old() const { return old_value_ != nullptr; }

  const rapidjson::Value &new_value() const { return *new_value_; }

  const rapidjson::Value &old_value() const {
    assert(has_old());

    return *old_value_;
  }

  rapidjson::Value::ConstObject new_object() const {
    return new_value_->GetObject();
  }

  bool new_empty() const { return new_value_->GetObject().MemberCount() == 0; }

 private:
  const rapidjson::Value *new_value_ = nullptr;
  const rapidjson::Value *old_value_ = nullptr;
};

class JSONInputArray {
 public:
  JSONInputArray() {}
  JSONInputArray(const JSONInputArray &) = default;

  explicit JSONInputArray(const rapidjson::Value &value) : new_value_(&value) {}

  JSONInputArray(const rapidjson::Value &value,
                 const rapidjson::Value &old_value)
      : new_value_(&value), old_value_(&old_value) {}

  bool has_new() const { return new_value_ != nullptr; }
  bool has_old() const { return old_value_ != nullptr; }

  rapidjson::Value::ConstArray new_array() const {
    return new_value_->GetArray();
  }

  rapidjson::Value::ConstArray old_array() const {
    return old_value_->GetArray();
  }

  bool new_empty() const { return !new_value_ || new_value_->Empty(); }

  const rapidjson::Value &new_value() const { return *new_value_; }
  const rapidjson::Value &old_value() const { return *old_value_; }

 private:
  const rapidjson::Value *new_value_ = nullptr;
  const rapidjson::Value *old_value_ = nullptr;
};

// An element of a list.
JSONInputObject make_input_object(const rapidjson::Value &element,
                                  const std::string &table);

JSONInputArray make_input_array(const JSONInputObject::MemberReference &ref,
                                const std::string &table,
                                const std::string &field = "");

JSONInputObject make_input_object(const JSONInputObject::MemberReference &ref,
                                  const std::string &table,
                                  const std::string &field = "");

}  // namespace dv
}  // namespace database
}  // namespace mrs

#endif  // ROUTER_SRC_MYSQL_REST_SERVICE_INCLUDE_MRS_DATABASE_JSON_MAPPER_VIEW_JSON_INPUT_H_
