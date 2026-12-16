/*
  Copyright (c) 2026, MariaDB plc.

  This program is free software; you can redistribute it and/or modify
  it under the terms of the GNU General Public License, version 2.0,
  as published by the Free Software Foundation.

  This program is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with this program; if not, write to the Free Software
  Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
*/

#ifndef MRSD_FUZZ_FUZZ_UTIL_H
#define MRSD_FUZZ_FUZZ_UTIL_H

#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

namespace mrsd {
namespace fuzz {

// A property that must hold whatever the input: abort, so that libFuzzer
// keeps the input and reports it. context: what to print with it.
#define MRSD_FUZZ_CHECK(cond, context)                                    \
  do {                                                                    \
    if (!(cond)) {                                                        \
      const std::string mrsd_ctx{context};                                \
      std::fprintf(stderr, "%s:%d: check failed: %s\n  %.*s\n", __FILE__, \
                   __LINE__, #cond, static_cast<int>(mrsd_ctx.size()),    \
                   mrsd_ctx.data());                                      \
      std::abort();                                                       \
    }                                                                     \
  } while (0)

/**
 * Why a generated SQL fragment is unsafe, or empty when it is safe.
 *
 * The fragment is scanned as MariaDB scans it with the default sql_mode
 * (backslash escapes on, ANSI_QUOTES off): '...' and "..." are strings in
 * which a backslash escapes the next character and a doubled quote stands
 * for itself; `...` is an identifier in which a doubled backtick stands for
 * itself. Outside of them a fragment built from a request may not end a
 * statement (;) or start a comment (#, -- , /*), and every string and
 * identifier must be closed: else a value from the request has left its
 * literal.
 */
inline std::string sql_quoting_problem(std::string_view sql) {
  enum class State { kCode, kString, kIdentifier } state = State::kCode;
  char quote = 0;
  for (size_t i = 0; i < sql.size(); ++i) {
    const char c = sql[i];
    const char next = i + 1 < sql.size() ? sql[i + 1] : '\0';
    switch (state) {
      case State::kCode:
        if (c == '\'' || c == '"') {
          state = State::kString;
          quote = c;
        } else if (c == '`') {
          state = State::kIdentifier;
        } else if (c == ';' || c == '#' || (c == '/' && next == '*') ||
                   (c == '-' && next == '-')) {
          const size_t len = (c == ';' || c == '#') ? 1 : 2;
          return "'" + std::string(sql.substr(i, len)) +
                 "' outside of a literal at " + std::to_string(i);
        }
        break;
      case State::kString:
        if (c == '\\') {
          ++i;  // the escaped character
        } else if (c == quote) {
          if (next == quote)
            ++i;
          else
            state = State::kCode;
        }
        break;
      case State::kIdentifier:
        if (c == '`') {
          if (next == '`')
            ++i;
          else
            state = State::kCode;
        }
        break;
    }
  }
  if (state == State::kString) return "string literal not closed";
  if (state == State::kIdentifier) return "identifier not closed";
  return {};
}

}  // namespace fuzz
}  // namespace mrsd

#endif  // MRSD_FUZZ_FUZZ_UTIL_H
