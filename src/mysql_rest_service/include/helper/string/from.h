/*
  Copyright (c) 2023, 2026, Oracle and/or its affiliates.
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

#ifndef ROUTER_SRC_MYSQL_REST_SERVICE_INCLUDE_HELPER_STRING_FROM_H_
#define ROUTER_SRC_MYSQL_REST_SERVICE_INCLUDE_HELPER_STRING_FROM_H_

#include <cstdint>
#include <cstdlib>
#include <limits>
#include <type_traits>

#include "helper/string/generic.h"

namespace helper {

template <typename String>
uint64_t to_uint64(const String &str) {
  return strtoull(string::cstr(str), nullptr, 10);
}

// restd: atoi() without its undefined behaviour: the integer at the start of
// `str` (after white space, with an optional sign), 0 when there is none or
// `str` is null, and T's nearest limit when it does not fit in T.
template <typename T = int>
T to_int(const char *str) {
  static_assert(std::is_integral_v<T> && std::is_signed_v<T>);
  if (!str) return 0;
  const long long v = std::strtoll(str, nullptr, 10);  // saturates
  if (v < std::numeric_limits<T>::min()) return std::numeric_limits<T>::min();
  if (v > std::numeric_limits<T>::max()) return std::numeric_limits<T>::max();
  return static_cast<T>(v);
}

}  // namespace helper

#endif  // ROUTER_SRC_MYSQL_REST_SERVICE_INCLUDE_HELPER_STRING_FROM_H_
