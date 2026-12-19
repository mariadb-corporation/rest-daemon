/*
  Copyright (c) 2021, 2026, Oracle and/or its affiliates.
  Copyright (c) 2026, MariaDB plc.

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

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>

#include "http/base/headers.h"

namespace http::base {

namespace {
char ascii_lower(char c) {
  return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}
}  // namespace

bool compare_case_insensitive(const std::string &l, const std::string_view &r) {
  // restd: compares every byte; strncasecmp() stopped at a NUL, and a view
  // need not end in one.
  return std::equal(l.begin(), l.end(), r.begin(), r.end(), [](char a, char b) {
    return ascii_lower(a) == ascii_lower(b);
  });
}

Headers::Headers() = default;

Headers::Headers(Headers &&other) : map_{std::move(other.map_)} {}

Headers::~Headers() = default;

void Headers::add(const std::string_view &key, std::string &&value) {
  remove(key);
  map_.emplace_back(key, std::move(value));
}

void Headers::insert(Iterator it, const std::string_view &key,
                     std::string &&value) {
  map_.insert(it, Map::value_type{key, std::move(value)});
}

Headers::Iterator Headers::begin() { return map_.begin(); }

Headers::Iterator Headers::end() { return map_.end(); }

Headers::CIterator Headers::begin() const { return map_.begin(); }

Headers::CIterator Headers::end() const { return map_.end(); }

const std::string *Headers::find(const std::string_view &key) const {
  for (auto &element : map_) {
    if (compare_case_insensitive(element.first, key)) return &element.second;
  }

  return nullptr;
}

const char *Headers::find_cstr(const char *key) const {
  std::string_view const sv_key{key};
  for (const auto &element : map_) {
    if (compare_case_insensitive(element.first, sv_key)) {
      return element.second.c_str();
    }
  }

  return nullptr;
}

uint32_t Headers::size() const { return map_.size(); }

void Headers::clear() { return map_.clear(); }

void Headers::remove(const std::string_view &key) {
  auto it = std::find_if(map_.begin(), map_.end(),
                         [&key](const auto &element) -> bool {
                           return compare_case_insensitive(element.first, key);
                         });
  if (it != map_.end()) map_.erase(it);
}

}  // namespace http::base
