/*
  Copyright (c) 2026, MariaDB plc.

  This program is free software; you can redistribute it and/or modify
  it under the terms of the GNU General Public License, version 2.0,
  as published by the Free Software Foundation.

  This program is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License, version 2.0, for more details.

  You should have received a copy of the GNU General Public License
  along with this program; if not, write to the Free Software
  Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
*/

// The small helpers that see request data. The first byte selects one, the
// rest is its input:
//
//   0  helper::get_type_inside_text(): a value it does not call a string is
//      written into SQL without quotes (function and procedure parameters
//      from the URL), so it may hold only a number's characters.
//   1  helper::MediaDetector::detect() on an uploaded payload.
//   2  UniversalId::from_cstr(): 16 raw bytes round-trip; its SQL text is
//      X'<32 hex digits>'.
//   3  mrs::json::ParseFileSharingOptions on the options JSON of a content
//      set.
//   4  ResponseJsonTemplate: the input, split at NUL bytes, is the URL, the
//      items name and JSON documents; the response is valid JSON.
//
// Checked besides: no crash, no undefined behaviour.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <my_rapidjson_size_t.h>
#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include "fuzz_util.h"
#include "helper/json/text_to.h"
#include "helper/media_detector.h"
#include "helper/mysql_numeric_value.h"
#include "mrs/database/entry/universal_id.h"
#include "mrs/json/parse_file_sharing_options.h"
#include "mrs/json/response_json_template.h"

namespace {

void numeric_text(const std::string &value) {
  if (helper::get_type_inside_text(value) == helper::kDataString) return;
  bool digit = false;
  for (const char c : value) {
    MRSD_FUZZ_CHECK(std::string_view("0123456789+-.eE").find(c) !=
                        std::string_view::npos,
                    "written unquoted: '" + value + "'");
    digit |= c >= '0' && c <= '9';
  }
  MRSD_FUZZ_CHECK(digit, "number without digits: '" + value + "'");
}

void media(const std::string &payload) {
  static helper::MediaDetector detector;
  detector.detect(payload);
}

void universal_id(const std::string &value) {
  using mrs::database::entry::UniversalId;
  const auto id = UniversalId::from_cstr(
      value.data(), static_cast<uint32_t>(value.size()));
  if (value.size() == UniversalId::k_size) {
    MRSD_FUZZ_CHECK(std::string_view(reinterpret_cast<const char *>(
                                         id.raw.data()),
                                     id.raw.size()) == value,
                    "16 raw bytes changed");
  }

  const std::string text = id.to_string();
  MRSD_FUZZ_CHECK(text.size() == 2 * UniversalId::k_size, "to_string: " + text);
  MRSD_FUZZ_CHECK(text.find_first_not_of("0123456789abcdef") ==
                      std::string::npos,
                  "to_string: " + text);

  const std::string sql = mrs::database::entry::to_sqlstring(id).str();
  MRSD_FUZZ_CHECK(sql == "X'" + text + "'", "to_sqlstring: " + sql);
}

void file_sharing_options(const std::string &json) {
  helper::json::text_to_handler<mrs::json::ParseFileSharingOptions>(json);
}

void response_template(const std::string &input) {
  // URL \0 items-name \0 document \0 document ...
  std::vector<std::string> parts;
  size_t begin = 0;
  for (size_t end; (end = input.find('\0', begin)) != std::string::npos;
       begin = end + 1)
    parts.push_back(input.substr(begin, end - begin));
  parts.push_back(input.substr(begin));
  if (parts.size() < 2) return;

  mrs::json::ResponseJsonTemplate response;
  response.begin_resultset(parts[0], parts[1], {});
  for (size_t i = 2; i < parts.size(); ++i) {
    // The documents come from the server: well-formed JSON objects. As
    // rapidjson's parser lets a few malformed inputs through (a stray byte
    // before the document), push what its writer makes of them.
    rapidjson::Document doc;
    doc.Parse(parts[i].data(), parts[i].size());
    if (doc.HasParseError() || !doc.IsObject()) continue;
    rapidjson::StringBuffer text;
    rapidjson::Writer<rapidjson::StringBuffer> writer(text);
    doc.Accept(writer);
    response.push_json_document(text.GetString());
  }
  response.end_resultset();
  const std::string result = response.get_result();

  rapidjson::Document doc;
  doc.Parse(result.data(), result.size());
  MRSD_FUZZ_CHECK(!doc.HasParseError() && doc.IsObject(),
                  "response is not a JSON object: " + result);
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size < 1) return 0;
  const std::string input(reinterpret_cast<const char *>(data + 1), size - 1);
  switch (data[0] % 5) {
    case 0:
      numeric_text(input);
      break;
    case 1:
      media(input);
      break;
    case 2:
      universal_id(input);
      break;
    case 3:
      file_sharing_options(input);
      break;
    case 4:
      response_template(input);
      break;
  }
  return 0;
}
