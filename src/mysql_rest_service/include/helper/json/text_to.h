/*
  Copyright (c) 2022, 2026, Oracle and/or its affiliates.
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

#ifndef ROUTER_SRC_REST_MRS_SRC_HELPER_JSON_TEXT_TO_H_
#define ROUTER_SRC_REST_MRS_SRC_HELPER_JSON_TEXT_TO_H_

#include <optional>
#include <string_view>
#include <type_traits>

#include <my_rapidjson_size_t.h>
#include <rapidjson/document.h>
#include <rapidjson/memorystream.h>
#include <rapidjson/reader.h>

#include "mysql/harness/stdx/expected.h"

namespace helper {
namespace json {

// restd: the deepest a client's JSON may nest arrays and objects. The parser
// and the code that walks a document recurse once or more per level, so a
// deeper document could run a thread out of stack.
constexpr int k_max_nesting_depth{100};

/**
 * Whether text nests arrays and objects deeper than max_depth levels.
 *
 * Brackets inside strings do not count. Anything else wrong with the text is
 * left to the parser.
 */
inline bool nests_deeper_than(std::string_view text,
                              int max_depth = k_max_nesting_depth) {
  int depth = 0;
  bool in_string = false;
  for (std::size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    if (in_string) {
      if (c == '\\')
        ++i;
      else if (c == '"')
        in_string = false;
    } else if (c == '"') {
      in_string = true;
    } else if (c == '[' || c == '{') {
      if (++depth > max_depth) return true;
    } else if (c == ']' || c == '}') {
      --depth;
    }
  }
  return false;
}

template <typename Container>
std::string_view as_text(const Container &c) {
  return {reinterpret_cast<const char *>(c.data()), c.size()};
}

/**
 * Convert text representation of json object/value to type defined by
 * 'Handler'.
 *
 * The 'Handler' must be a child class of `rapidjson::BaseReaderHandler`. The
 * child class must contain type/alias definition of returned result, under
 * "Result" alias and `get_result` method. For example:
 *
 *     class HandlerSomeExample
 *          : rapidjson::BaseReaderHandler<rapidjson::UTF8<>,HandlerSomeExample>
 * { public: using Result = std::string;
 *
 *         ...
 *      };
 */
template <typename Handler, typename Container>
rapidjson::ParseResult parse(Handler *handler, const Container &c) {
  static_assert(
      std::is_same<typename Container::value_type, char>::value ||
      std::is_same<typename Container::value_type, unsigned char>::value);
  if (c.size() == 0) {
    return {rapidjson::kParseErrorDocumentEmpty, 0};
  }
  if (nests_deeper_than(as_text(c)))
    return {rapidjson::kParseErrorTermination, 0};
  rapidjson::MemoryStream memory_stream{
      reinterpret_cast<const char *>(&*c.begin()), c.size()};
  rapidjson::Reader read;

  return read.Parse<Handler::k_parse_flags>(memory_stream, *handler);
}

// restd: every text_to of a Document parses here. Text that nests deeper
// than k_max_nesting_depth is not parsed: doc is left holding a parse error.
inline bool text_to(rapidjson::Document *doc, std::string_view text) {
  if (nests_deeper_than(text)) {
    doc->Parse("", 0);
    return false;
  }
  doc->Parse(text.data(), text.size());
  return !doc->HasParseError();
}

template <typename Container>
bool text_to(rapidjson::Document *doc, const Container &c) {
  static_assert(
      std::is_same<typename Container::value_type, char>::value ||
      std::is_same<typename Container::value_type, unsigned char>::value);
  if (c.size() == 0) {
    return false;
  }
  return text_to(doc, as_text(c));
}

// as before: the text ends at its first NUL
inline bool text_to(rapidjson::Document *doc, const std::string &str) {
  return text_to(doc, std::string_view{str.c_str()});
}

inline bool text_to(rapidjson::Document *doc, const char *str) {
  return text_to(doc, std::string_view{str});
}

inline bool text_to(rapidjson::Document::Object *obj, const std::string &str) {
  rapidjson::Document doc;

  if (!text_to(&doc, str)) return false;
  if (!doc.IsObject()) return false;

  *obj = doc.GetObject();

  return true;
}

inline bool text_to(rapidjson::Value *val, const std::string &str) {
  rapidjson::Document doc;

  if (!text_to(&doc, str)) return false;
  if (!doc.IsObject()) return false;

  *val = doc.GetObject();

  return true;
}

/**
 * Convert text representation of json object/value to type defined by
 * 'Handler'.
 *
 * The 'Handler' must be a child class of `rapidjson::BaseReaderHandler`. The
 * child class must contain type/alias definition of returned result, under
 * "Result" alias and `get_result` method. For example:
 *
 *     class HandlerSomeExample
 *          : rapidjson::BaseReaderHandler<rapidjson::UTF8<>,HandlerSomeExample>
 * { public: using Result = std::string;
 *
 *         ...
 *      };
 */
template <typename Handler, typename Container, typename... HandlerArgs>
stdx::expected<typename Handler::Result, rapidjson::ParseErrorCode>
text_to_handler(const Container &c, HandlerArgs &&...args) {
  Handler handler(std::forward<HandlerArgs>(args)...);

  if (const auto parse_result = parse<Handler, Container>(&handler, c);
      parse_result.IsError())
    return stdx::unexpected(parse_result.Code());

  return handler.get_result();
}

inline rapidjson::Document text_to_document(const std::string &str) {
  rapidjson::Document result;
  text_to(&result, str);
  return result;
}

}  // namespace json
}  // namespace helper

#endif  // ROUTER_SRC_REST_MRS_SRC_HELPER_JSON_TEXT_TO_H_
