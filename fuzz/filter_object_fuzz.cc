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

// The `q` parameter of a GET on a REST object (?q=<filter object>): JSON
// from any client, turned into the WHERE and ORDER BY clauses of the query
// (mrs::database::FilterObjectGenerator).
//
// Checked: no crash, no undefined behaviour; a rejected filter is a
// std::exception (a 400 for the client); an accepted one gives SQL in which
// every value from the input stayed inside its literal
// (mrsd::fuzz::sql_quoting_problem).

#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <string>

#include <gtest/gtest.h>  // test_mrs_object_utils.h relies on it
#include <iostream>

#include "fuzz_util.h"
#include "mrs/database/filter_object_generator.h"
#include "test_mrs_object_utils.h"

namespace {

// A table with a column of each kind the generator treats differently, and
// a nested object, so that the paths of resolve_field() are reachable.
std::shared_ptr<mrs::database::entry::Object> object_metadata() {
  const int f = FieldFlag::WITH_FILTERING | FieldFlag::WITH_SORTING;
  return JsonMappingBuilder("mrstestdb", "actor")
      .field("id", "id", "INT", f | FieldFlag::PRIMARY)
      .field("name", "name", "VARCHAR(45)", f)
      .field("bin", "bin", "BINARY(16)", f)
      .field("doc", "doc", "JSON", f)
      .field("born", "born", "DATETIME", f)
      .field("flag", "flag", "BIT(1)", f)
      .field("place", "place", "GEOMETRY", f)
      .field("amount", "amount", "DECIMAL(10,2)", f)
      .field("hidden", "hidden", "INT", FieldFlag::NOFILTER)
      .field("off", "off", "INT", f | FieldFlag::DISABLED)
      .field_to_one("film",
                    ViewBuilder("film")
                        .field("filmId", "film_id", "INT", f)
                        .field("title", "title", "VARCHAR(100)", f),
                    false, {{"film_id", "film_id"}})
      .resolve();
}

void check_sql(const std::string &sql, const std::string &input) {
  const auto problem = mrsd::fuzz::sql_quoting_problem(sql);
  MRSD_FUZZ_CHECK(problem.empty(), problem + "\n  sql: " + sql +
                                       "\n  filter: " + input);
}

void run(std::shared_ptr<mrs::database::entry::Object> object, bool joins,
         const std::string &input) {
  mrs::database::FilterObjectGenerator generator(object, joins, 0);
  try {
    generator.parse(input);
  } catch (const std::exception &) {
    return;  // a 400 for the client
  }
  check_sql(generator.get_result().str(), input);
  check_sql(generator.get_asof().str(), input);
}

}  // namespace

extern "C" int LLVMFuzzerInitialize(int *, char ***) {
  mrsd::fuzz::init_quiet_logging();
  return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  static const auto object = object_metadata();
  const std::string input(reinterpret_cast<const char *>(data), size);

  run({}, false, input);
  run(object, false, input);
  run(object, true, input);
  return 0;
}
