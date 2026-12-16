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

// The request target and the Accept header of a request: http::base::Uri
// (path, query parameters, percent-decoding), http_uri_path_canonicalize
// (which the static files and the request router rely on) and
// mrs::http::HeaderAccept.
//
// Checked: no crash, no undefined behaviour; a request path (origin form)
// that parses, written by join(), parses again to the same text; a canonical path starts with '/' and has no "." or
// ".." segment, and canonicalizing it again changes nothing.

#include <cstddef>
#include <cstdint>
#include <exception>
#include <string>

#include "fuzz_util.h"
#include "http/base/uri.h"
#include "mrs/http/header_accept.h"

namespace {

bool has_dot_segment(const std::string &path) {
  size_t start = 0;
  while (start <= path.size()) {
    size_t end = path.find('/', start);
    if (end == std::string::npos) end = path.size();
    const auto segment = path.substr(start, end - start);
    if (segment == "." || segment == "..") return true;
    start = end + 1;
  }
  return false;
}

}  // namespace

extern "C" int LLVMFuzzerInitialize(int *, char ***) {
  mrsd::fuzz::init_quiet_logging();
  return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  const std::string input(reinterpret_cast<const char *>(data), size);

  // An invalid URI throws (mysqlrouter::URIError); the server answers 400
  // when it catches it (http_request_fuzz runs the server's code).
  try {
    http::base::Uri uri(input);
    // the origin form (/path?query) is what a server gets; absolute URIs
    // with an empty authority don't round-trip ("http://:///p" is written as
    // "http:/p", which reads back as "http:p") and never reach it
    const bool origin_form =
        input.size() >= 1 && input[0] == '/' && (input.size() < 2 || input[1] != '/');
    if (!uri.empty() && origin_form) {
      const auto joined = uri.join();
      std::string joined_again;
      try {
        joined_again = http::base::Uri(joined).join();
      } catch (const std::exception &e) {
        joined_again = std::string("(throws: ") + e.what() + ")";
      }
      MRSD_FUZZ_CHECK(joined_again == joined,
                      "input: " + input + "\n  joined: " + joined +
                          "\n  joined again: " + joined_again);
      for (const auto &[key, value] : uri.get_query_elements()) {
        (void)key;
        (void)value;
      }
      (void)uri.get_path_elements();
    }
  } catch (const std::exception &) {
  }

  const auto canonical = http::base::http_uri_path_canonicalize(input);
  if (!canonical.empty()) {
    MRSD_FUZZ_CHECK(canonical[0] == '/', "input: " + input +
                                             "\n  canonical: " + canonical);
    MRSD_FUZZ_CHECK(!has_dot_segment(canonical),
                    "input: " + input + "\n  canonical: " + canonical);
    MRSD_FUZZ_CHECK(
        http::base::http_uri_path_canonicalize(canonical) == canonical,
        "input: " + input + "\n  canonical: " + canonical);
  }

  try {
    mrs::http::HeaderAccept accept(input.c_str());
    (void)accept.is_acceptable("application/json");
    (void)accept.is_acceptable("text/html");
    (void)accept.is_acceptable(input);
  } catch (const std::exception &) {
    // a 400 for the client
  }
  return 0;
}
