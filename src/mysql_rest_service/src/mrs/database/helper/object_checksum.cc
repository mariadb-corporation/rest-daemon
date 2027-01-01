/*
  Copyright (c) 2023, 2026, Oracle and/or its affiliates.
  Copyright (c) 2026, 2027, MariaDB plc.

  This program is free software; you can redistribute it and/or modify
  it under the terms of the GNU General Public License, version 2.0,
  as published by the Free Software Foundation.

  This program is designed to work with certain software (including
  but not limited to OpenSSL) that is licensed under separate terms,
  as designated in a particular file or component or in included license
  documentation.  The authors of MySQL and, with respect to its
  modifications and additions, MariaDB plc hereby grant you an additional
  permission to link the program and your derivative works with the
  separately licensed software that they have either included with
  the program or referenced in the documentation.

  This program is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with this program; if not, write to the Free Software
  Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
*/

#include <bit>  // bit_cast
#include <array>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include <my_rapidjson_size_t.h>
#include <rapidjson/document.h>

#include <rapidjson/prettywriter.h>

#include "helper/digester/sha256_digest.h"
#include "helper/json/rapid_json_to_text.h"
#include "mrs/database/helper/object_checksum.h"
#include "mysql/harness/stdx/bit.h"  // byteswap

namespace mrs {
namespace database {

using ForeignKeyReference = entry::ForeignKeyReference;
using Table = entry::Table;

namespace {

[[maybe_unused]] inline std::string pprint_json(const rapidjson::Value &doc) {
  rapidjson::StringBuffer json_buf;
  {
    rapidjson::PrettyWriter<rapidjson::StringBuffer> json_writer(json_buf);

    doc.Accept(json_writer);
  }

  return std::string(json_buf.GetString(), json_buf.GetLength());
}

class JsonCopyBuilder {
 public:
  JsonCopyBuilder() = default;
  JsonCopyBuilder(const JsonCopyBuilder &) = delete;
  JsonCopyBuilder &operator=(const JsonCopyBuilder &) = delete;

  void on_field(const std::string &name, rapidjson::Value value,
                [[maybe_unused]] std::string_view s) {
    if (skip_depth_ > 0) return;

    auto &target = current_object();

    if (target.IsArray())
      target.PushBack(value, doc_.GetAllocator());
    else
      target.AddMember(make_string(name), value, doc_.GetAllocator());
  }

  void on_elem(rapidjson::Value value, std::string_view) {
    if (skip_depth_ > 0) return;

    current_object().PushBack(value, doc_.GetAllocator());
  }

  void on_start_object(const ForeignKeyReference *field, bool enabled) {
    if (skip_depth_ > 0) {
      skip_depth_++;
      return;
    }
    if (!enabled) {
      skip_depth_ = 1;
      return;
    }

    rapidjson::Value object(rapidjson::kObjectType);

    if (field)
      stack_.emplace_back(make_string(field->name), field, std::move(object));
    else
      stack_.emplace_back(rapidjson::Value(), field, std::move(object));
  }

  void on_start_array_object(bool enabled) {
    if (skip_depth_ > 0) {
      skip_depth_++;
      return;
    }
    if (!enabled) {
      skip_depth_ = 1;
      return;
    }
    rapidjson::Value object(rapidjson::kObjectType);

    const auto *field = stack_.back().field;
    stack_.emplace_back(rapidjson::Value(), field, std::move(object));
  }

  void on_start_literal_object(std::string_view field, bool enabled) {
    if (skip_depth_ > 0) {
      skip_depth_++;
      return;
    }
    if (!enabled) {
      skip_depth_ = 1;
      return;
    }
    rapidjson::Value object(rapidjson::kObjectType);

    stack_.emplace_back(make_string(field), nullptr, std::move(object));
  }

  void on_end_object() {
    if (skip_depth_ > 0) {
      skip_depth_--;
      return;
    }

    assert(!stack_.empty());

    auto object = std::move(stack_.back());
    stack_.pop_back();

    if (stack_.empty()) {
      static_cast<rapidjson::Value &>(doc_).Swap(object.value);
    } else {
      // the fields of an unnested object went to its parent already
      if (object.field && object.field->unnest) return;

      auto &parent = current_object();
      if (parent.IsObject())
        parent.AddMember(object.name, object.value, doc_.GetAllocator());
      else
        parent.PushBack(object.value, doc_.GetAllocator());
    }
  }

  void on_start_array(const ForeignKeyReference *field, bool enabled) {
    if (skip_depth_ > 0) {
      skip_depth_++;
      return;
    }
    if (!enabled) {
      skip_depth_ = 1;
      return;
    }
    rapidjson::Value array(rapidjson::kArrayType);

    if (field)
      stack_.emplace_back(make_string(field->name), field, std::move(array));
    else
      stack_.emplace_back(rapidjson::Value(), field, std::move(array));
  }

  void on_start_literal_array(std::string_view field, bool enabled) {
    if (skip_depth_ > 0) {
      skip_depth_++;
      return;
    }
    if (!enabled) {
      skip_depth_ = 1;
      return;
    }
    rapidjson::Value array(rapidjson::kArrayType);

    stack_.emplace_back(make_string(field), nullptr, std::move(array));
  }

  void on_end_array() {
    if (skip_depth_ > 0) {
      skip_depth_--;
      return;
    }
    assert(!stack_.empty());

    auto object = std::move(stack_.back());
    stack_.pop_back();

    assert(!stack_.empty());
    auto &parent = current_object();

    if (parent.IsObject())
      parent.AddMember(object.name, object.value, doc_.GetAllocator());
    else
      parent.PushBack(object.value, doc_.GetAllocator());
  }

  rapidjson::Document &document() { return doc_; }

  rapidjson::Value make_string(std::string_view s) {
    rapidjson::Value value;
    value.SetString(s.data(), s.length(), doc_.GetAllocator());
    return value;
  }

  rapidjson::Value &current_object() {
    auto iter = stack_.rbegin();

    const ForeignKeyReference *prev_fk = nullptr;
    iter = stack_.rbegin();
    while (iter != stack_.rend()) {
      const auto *fk = iter->field;
      if (!fk || !fk->unnest) {
        return iter->value;
      }
      if (prev_fk && prev_fk->unnest && fk->to_many) {
        if (fk->unnest && !prev_fk->to_many) ++iter;
        return iter->value;
      }
      prev_fk = fk;
      ++iter;
    }
    if (iter != stack_.rend()) {
      return iter->value;
    }
    return stack_.front().value;
  }

 private:
  struct Container {
    Container(rapidjson::Value n, const ForeignKeyReference *f,
              rapidjson::Value v)
        : name(std::move(n)), field(f), value(std::move(v)) {}

    rapidjson::Value name;
    const ForeignKeyReference *field;
    rapidjson::Value value;
  };

  // restd: most rows fit in here. Without it the pool takes 64 KB from the
  // heap for each row, and the threads wait for each other in the allocator.
  char buffer_[16 * 1024];
  rapidjson::Document::AllocatorType pool_{buffer_, sizeof(buffer_)};
  rapidjson::Document doc_{rapidjson::kObjectType, &pool_};
  std::vector<Container> stack_;
  int skip_depth_ = 0;
};

class ChecksumBuilder {
 public:
  explicit ChecksumBuilder(helper::interface::Digester *digest)
      : digest_(digest) {}

  // To be called before the digest is asked for its result.
  void flush() {
    digest_->update({buffer_.data(), used_});
    used_ = 0;
  }

  void on_field(const std::string &name, const rapidjson::Value &value,
                std::string_view data) {
    if (skip_depth_ > 0) {
      return;
    }
    if (value.IsString()) {
      add("\"");
      add(name);
      add("\":\"");
      add(data);
      add("\"");
    } else {
      add("\"");
      add(name);
      add("\":");
      add(data);
    }
  }

  void on_elem(const rapidjson::Value &value, std::string_view data) {
    if (skip_depth_ > 0) return;
    if (value.IsString()) {
      add("\"");
      add(data);
      add("\"");
    } else {
      add(data);
    }
  }

  void on_start_object(const entry::ObjectField *field, bool enabled) {
    if (skip_depth_ > 0) {
      skip_depth_++;
      return;
    }
    if (!enabled) {
      skip_depth_ = 1;
      return;
    }
    if (field) {
      add("\"");
      add(field->name);
      add("\":{");
    } else {
      add("{");
    }
  }

  void on_start_array_object() {
    if (skip_depth_ > 0) {
      skip_depth_++;
      return;
    }
    add("{");
  }

  void on_start_literal_object(std::string_view field, bool enabled) {
    if (skip_depth_ > 0) {
      skip_depth_++;
      return;
    }
    if (!enabled) {
      skip_depth_ = 1;
      return;
    }
    if (field.empty()) {
      add("{");
    } else {
      add("\"");
      add(field);
      add("\":{");
    }
  }

  void on_end_object() {
    if (skip_depth_ > 0) {
      skip_depth_--;
      return;
    }
    add("}");
  }

  void on_start_array(const entry::ObjectField *field, bool enabled) {
    if (skip_depth_ > 0) {
      skip_depth_++;
      return;
    }
    if (!enabled) {
      skip_depth_ = 1;
      return;
    }
    if (field) {
      add("\"");
      add(field->name);
      add("\":[");
    } else {
      add("[");
    }
  }

  void on_start_literal_array(std::string_view field, bool enabled) {
    if (skip_depth_ > 0) {
      skip_depth_++;
      return;
    }
    if (!enabled) {
      skip_depth_ = 1;
      return;
    }
    if (field.empty()) {
      add("[");
    } else {
      add("\"");
      add(field);
      add("\":[");
    }
  }

  void on_end_array() {
    if (skip_depth_ > 0) {
      skip_depth_--;
      return;
    }
    add("]");
  }

 private:
  void add(std::string_view data) {
    if (data.size() > buffer_.size() - used_) {
      flush();
      if (data.size() > buffer_.size()) {
        digest_->update(data);
        return;
      }
    }
    std::copy(data.begin(), data.end(), buffer_.begin() + used_);
    used_ += data.size();
  }

  int skip_depth_ = 0;

  helper::interface::Digester *digest_;

  // restd: what is hashed comes in pieces of a few bytes; the digest gets them
  // together
  std::array<char, 512> buffer_;
  size_t used_ = 0;
};

class PathTracker {
 public:
  PathTracker() = delete;

  PathTracker(const char separator, bool no_root)
      : separator_(separator), no_root_(no_root) {
    if (!no_root) path_.push_back(separator_);
  }

  bool empty() const {
    return path_.empty() || (path_.size() == 1 && !no_root_);
  }

  std::string_view path() const { return path_; }

  std::string_view current() const {
    auto last = path_.rfind(separator_);
    if (last == std::string::npos || last == 0) return path_;
    return std::string_view{path_.data() + last + 1};
  }

  std::string_view prefix() const {
    auto last = path_.rfind(separator_);
    if (last == std::string::npos || last == 0) return "";
    return std::string_view{path_.data(), last};
  }

  PathTracker &pushd(std::string_view elem) {
    if (elem.empty()) {
      unnest_.push_back(true);
      return *this;
    }
    assert(elem.find(separator_) == std::string::npos);

    unnest_.push_back(false);
    if (!empty()) path_.push_back(separator_);
    path_.append(elem);

    return *this;
  }

  PathTracker &popd() {
    if (unnest_.back()) {
      unnest_.pop_back();
      return *this;
    }
    unnest_.pop_back();

    if (empty()) throw std::logic_error("empty path");

    auto last = path_.rfind(separator_);
    if (last == std::string::npos || last == 0)
      path_.clear();
    else
      path_.resize(last);

    return *this;
  }

 private:
  const char separator_;
  const bool no_root_;

  std::string path_;
  std::vector<bool> unnest_;
};

struct ChecksumHandler
    : public rapidjson::BaseReaderHandler<rapidjson::UTF8<>, ChecksumHandler> {
  enum class ContainerType { OBJECT, ARRAY };

  ChecksumHandler(const Table *object, helper::interface::Digester *digest)
      : ChecksumHandler(object, nullptr, digest) {}

  // creates a filtered copy of the traversed object
  ChecksumHandler(const Table *object, const dv::ObjectFieldFilter *filter,
                  helper::interface::Digester *digest)
      : object_({object}), path_('.', true), filter_(filter) {
    if (digest) digest_.emplace(digest);
  }

  // restd: plain pointers; the caller keeps the metadata alive
  std::vector<const Table *> object_;
  const entry::ObjectField *current_field_ = nullptr;
  // current_field_ as what it is; at most one of them is set
  const entry::Column *current_column_ = nullptr;
  const ForeignKeyReference *current_ref_ = nullptr;
  bool current_field_is_builtin_ = false;
  PathTracker path_;
  std::vector<ContainerType> context_;

  JsonCopyBuilder copy_;
  std::optional<ChecksumBuilder> digest_;

  std::optional<std::string> json_literal_field_;
  size_t json_literal_nesting_ = 0;
  bool json_literal_nocheck_ = false;
  bool json_literal_include_ = true;

  const dv::ObjectFieldFilter *filter_ = nullptr;

  rapidjson::Document &document() { return copy_.document(); }

  void parse(std::string_view doc) {
    rapidjson::Reader reader;
    rapidjson::MemoryStream ms(doc.data(), doc.length());
    reader.Parse(ms, *this);

    if (digest_) digest_->flush();
  }

  void set_current_field(const entry::ObjectField *field) {
    current_field_ = field;
    current_column_ = dynamic_cast<const entry::Column *>(field);
    current_ref_ = current_column_
                       ? nullptr
                       : dynamic_cast<const ForeignKeyReference *>(field);
  }

  void clear_current_field() {
    current_field_ = nullptr;
    current_column_ = nullptr;
    current_ref_ = nullptr;
  }

  bool Null() {
    push_value(rapidjson::Value(rapidjson::kNullType), {"null", 4});

    return true;
  }

  bool Bool(bool b) {
    push_value(
        rapidjson::Value(b ? rapidjson::kTrueType : rapidjson::kFalseType),
        {b ? "true" : "false", b ? 4U : 5U});
    return true;
  }

  bool Int(int i) {
    rapidjson::Value value;
    value.Set(i);

    if constexpr (std::endian::native == std::endian::big) {
      i = stdx::byteswap(i);
    }

    push_value(std::move(value),
               {reinterpret_cast<const char *>(&i), sizeof(i)});
    return true;
  }

  bool Uint(unsigned u) {
    rapidjson::Value value;
    value.Set(u);

    if constexpr (std::endian::native == std::endian::big) {
      u = stdx::byteswap(u);
    }

    push_value(std::move(value),
               {reinterpret_cast<const char *>(&u), sizeof(u)});
    return true;
  }

  bool Int64(int64_t i) {
    rapidjson::Value value;
    value.Set(i);

    if constexpr (std::endian::native == std::endian::big) {
      i = stdx::byteswap(i);
    }

    push_value(std::move(value),
               {reinterpret_cast<const char *>(&i), sizeof(i)});
    return true;
  }

  bool Uint64(uint64_t u) {
    rapidjson::Value value;
    value.Set(u);

    if constexpr (std::endian::native == std::endian::big) {
      u = stdx::byteswap(u);
    }

    push_value(std::move(value),
               {reinterpret_cast<const char *>(&u), sizeof(u)});
    return true;
  }

  bool Double(double d) {
    rapidjson::Value value;
    value.Set(d);

    if constexpr (std::endian::native == std::endian::big) {
      d = std::bit_cast<double>(stdx::byteswap(std::bit_cast<uint64_t>(d)));
    }

    push_value(std::move(value),
               {reinterpret_cast<const char *>(&d), sizeof(d)});
    return true;
  }

  bool String(const char *str, rapidjson::SizeType length,
              [[maybe_unused]] bool copy) {
    std::string_view tmp{str, length};
    push_value(copy_.make_string(tmp), tmp);
    return true;
  }

  bool StartObject() {
    ContainerType parent_type =
        context_.empty() ? ContainerType::OBJECT : context_.back();
    context_.push_back(ContainerType::OBJECT);

    // Possible cases:
    // - starting the root
    // - starting an object in an array
    // - starting an ignored nested object
    // - starting a valid nested object

    if (json_literal_nesting_ > 0) {
      if (parent_type == ContainerType::ARRAY) {
        copy_.on_start_literal_object("", include_field());
        if (digest_) digest_->on_start_literal_object("", check_field());
      } else {
        copy_.on_start_literal_object(json_literal_field_.value_or(""),
                                      include_field());
        if (digest_)
          digest_->on_start_literal_object(json_literal_field_.value_or(""),
                                           check_field());
      }
      json_literal_nesting_++;
      return true;
    }

    if (current_field_) {
      if (current_column_) {
        // we can have an Object in a plain data field if the field is for a
        // JSON type column
        json_literal_nesting_++;

        json_literal_nocheck_ = !current_table().with_check(*current_column_);
        json_literal_include_ = current_field_->enabled;

        copy_.on_start_literal_object(current_field_->name, include_field());
        if (digest_)
          digest_->on_start_literal_object(current_field_->name, check_field());
      } else {
        const auto *ref = current_ref_;
        object_.push_back(ref->ref_table.get());

        copy_.on_start_object(ref, ref->unnest ? true : include_field());
        if (digest_) digest_->on_start_object(ref, check_field());

        path_.pushd(ref->unnest ? "" : current_field_->name);
      }
      clear_current_field();
    } else if (current_field_is_builtin_) {
      json_literal_nesting_++;

      json_literal_nocheck_ = true;
      json_literal_include_ = true;
      copy_.on_start_literal_object(json_literal_field_.value_or(""),
                                    include_field());
      if (digest_)
        digest_->on_start_literal_object(json_literal_field_.value_or(""),
                                         check_field());
    } else {
      if (object_.size() == 1) {
        // root
        copy_.on_start_object(nullptr, true);
        if (digest_) digest_->on_start_object(nullptr, true);
      } else {
        // nested object list
        copy_.on_start_array_object(include_field());
        if (digest_) digest_->on_start_array_object();
      }
    }

    return true;
  }

  bool Key(const char *str, rapidjson::SizeType length,
           [[maybe_unused]] bool copy) {
    current_field_is_builtin_ = false;
    clear_current_field();

    if (json_literal_nesting_ > 0) {
      json_literal_field_ = {str, length};
      return true;
    }
    if (is_builtin_field({str, length})) {
      current_field_is_builtin_ = true;
      json_literal_field_ = {str, length};
      return true;
    }

    const auto *object = object_.back();
    if (!object) {
      assert(0);
      // ignore literal object items
      return true;
    }

    set_current_field(object->find_field({str, length}));
    if (!current_field_) {
      throw std::logic_error(std::string("JSON object field '")
                                 .append(str, length)
                                 .append("' not found"));
    }

    return true;
  }

  bool EndObject([[maybe_unused]] rapidjson::SizeType memberCount) {
    context_.pop_back();

    copy_.on_end_object();
    if (digest_) digest_->on_end_object();

    clear_current_field();

    if (json_literal_nesting_ > 0) {
      json_literal_nesting_--;
      json_literal_field_ = {};
      return true;
    }

    // if we're ending an object inside an array, then don't pop the context
    // stacks because all objects in the array are expected to have the same
    // type
    auto current = (context_.empty() ? ContainerType::OBJECT : context_.back());
    if (current != ContainerType::ARRAY) {
      object_.pop_back();

      if (!path_.empty()) path_.popd();
    }

    return true;
  }

  bool StartArray() {
    assert(!context_.empty());
    ContainerType parent_type = context_.back();
    context_.push_back(ContainerType::ARRAY);

    if (json_literal_nesting_ > 0) {
      if (parent_type == ContainerType::ARRAY) {
        copy_.on_start_literal_array("", include_field());
        if (digest_) digest_->on_start_literal_array("", check_field());
      } else {
        copy_.on_start_literal_array(json_literal_field_.value_or(""),
                                     include_field());
        if (digest_)
          digest_->on_start_literal_array(json_literal_field_.value_or(""),
                                          check_field());
      }
      json_literal_nesting_++;
      return true;
    }

    if (current_field_) {
      if (current_column_) {
        // we can have an Object in a plain data field if the field is for a
        // JSON type column
        json_literal_nesting_++;

        json_literal_nocheck_ = !current_table().with_check(*current_column_);
        json_literal_include_ = current_field_->enabled;

        copy_.on_start_literal_array(current_field_->name, include_field());
        if (digest_)
          digest_->on_start_literal_array(current_field_->name, check_field());
      } else if (current_ref_) {
        object_.push_back(current_ref_->ref_table.get());
        copy_.on_start_array(current_ref_, include_field());
        if (digest_) digest_->on_start_array(current_ref_, check_field());

        path_.pushd(current_field_->name);
      }

      clear_current_field();
    } else if (current_field_is_builtin_) {
      json_literal_nesting_++;

      json_literal_nocheck_ = true;
      json_literal_include_ = true;
      copy_.on_start_literal_array(json_literal_field_.value_or(""),
                                   include_field());
      if (digest_)
        digest_->on_start_literal_array(json_literal_field_.value_or(""),
                                        check_field());
    } else {
      assert(0);
    }

    return true;
  }

  bool EndArray([[maybe_unused]] rapidjson::SizeType elementCount) {
    context_.pop_back();

    copy_.on_end_array();
    if (digest_) digest_->on_end_array();

    clear_current_field();
    if (json_literal_nesting_ > 0) {
      json_literal_nesting_--;
      json_literal_field_ = {};
      return true;
    }

    object_.pop_back();
    path_.popd();

    return true;
  }

  bool is_builtin_field(std::string_view name) {
    return name == "links" || name == "_metadata";
  }

  const entry::Table &current_table() const { return *object_.back(); }

  bool check_field() const {
    bool with_check = false;
    if (current_column_) {
      with_check = current_table().with_check(*current_column_);
    } else if (current_ref_) {
      // references are checked if any of the child fields are checked and
      // enabled
      with_check =
          current_ref_->enabled && current_ref_->ref_table->needs_etag();

      return with_check;
    }

    bool result =
        (current_field_ && with_check && json_literal_nesting_ == 0) ||
        (json_literal_nesting_ != 0 && !json_literal_nocheck_);

    return result;
  }

  bool include_field() const {
    return (!current_field_ || current_field_->enabled) &&
           (!filter_ || !current_field_ ||
            filter_->is_included(path_.path(), current_field_->name)) &&
           (json_literal_nesting_ == 0 || json_literal_include_);
  }

  const std::string &field_name() const {
    // In a literal object, Key() sets it before each value; an array's values
    // take on_elem(), which needs no name.
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
    if (json_literal_nesting_ > 0) return *json_literal_field_;
    assert(current_field_);
    return current_field_->name;
  }

  void push_value(rapidjson::Value value, std::string_view repr) {
    if (digest_ && check_field()) {
      if (context_.back() == ContainerType::ARRAY) {
        digest_->on_elem(value, repr);
      } else {
        digest_->on_field(field_name(), value, repr);
      }
    }
    if (include_field()) {
      if (context_.back() == ContainerType::ARRAY) {
        copy_.on_elem(std::move(value), repr);
      } else {
        copy_.on_field(field_name(), std::move(value), repr);
      }
    }
  }
};

std::string string_to_hex(std::string_view s) {
  constexpr char hexmap[16] = {'0', '1', '2', '3', '4', '5', '6', '7',
                               '8', '9', 'A', 'B', 'C', 'D', 'E', 'F'};

  std::string encoded;

  encoded.reserve(s.size() * 2);

  for (const auto cur_char : s) {
    encoded.push_back(hexmap[(cur_char & 0xF0) >> 4]);
    encoded.push_back(hexmap[cur_char & 0x0F]);
  }

  return encoded;
}

}  // namespace

void digest_object(const std::shared_ptr<entry::Object> &object,
                   std::string_view doc, helper::interface::Digester *digest) {
  ChecksumHandler handler(object.get(), digest);
  handler.parse(doc);
}

std::string compute_checksum(const std::shared_ptr<entry::Object> &object,
                             std::string_view doc) {
  // note: checksum is calculated by following fields in order of appearance in
  // the JSON document, thus it is only suitable for use in documents generated
  // by JsonQueryBuilder, which builds JSON in Table order

  helper::digester::Sha256Digest digest;

  digest_object(object, doc, &digest);

  return string_to_hex(digest.finalize());
}

/**
 * @brief Performs various post-processing tasks on a JSON document produced for
 * a json view.
 *
 * - unnest references
 * - exclude fields that are disabled
 * - calculate checksum and embed the etag field
 *
 */
std::string post_process_json(const std::shared_ptr<entry::Object> &view,
                              const dv::ObjectFieldFilter &filter,
                              const std::string &gtid, std::string_view doc,
                              bool compute_checksum) {
  compute_checksum = compute_checksum && view->needs_etag();

  std::optional<helper::digester::Sha256Digest> digest;
  if (compute_checksum) digest.emplace();

  ChecksumHandler handler(view.get(), &filter, digest ? &*digest : nullptr);
  handler.parse(doc);

  auto &new_doc = handler.document();
  auto &allocator = new_doc.GetAllocator();

  if (compute_checksum || !gtid.empty()) {
    rapidjson::Value metadata_object(rapidjson::kObjectType);

    if (compute_checksum) {
      metadata_object.AddMember(
          "etag",
          rapidjson::Value(string_to_hex(digest->finalize()), allocator),
          allocator);
    }
    if (!gtid.empty()) {
      metadata_object.AddMember("gtid", rapidjson::Value(gtid, allocator),
                                allocator);
    }
    new_doc.AddMember("_metadata", metadata_object, allocator);
  }

  return helper::json::to_string(new_doc);
}

}  // namespace database
}  // namespace mrs
