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

// The JSON body of a POST or PUT to a REST table, as JsonMappingUpdater
// turns it into SQL (insert, update, the nested to-one and to-many rows),
// over a fixed object with a column of each type the mapper converts
// differently. The first byte picks insert or update, the rest is the body.
// A session that records the statements stands in for the server; for an
// update it returns a current row.
//
// Checked: no crash, no undefined behaviour; a rejected body is a
// std::exception or an mrs::interface::HttpResult (a 400 for the client);
// every statement keeps the values of the body inside their literals
// (mrsd::fuzz::sql_quoting_problem).

#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <string>
#include <vector>

// test_mrs_object_utils.h relies on both
#include <gtest/gtest.h>
#include <iostream>

#include "fuzz_util.h"
#include "mrs/database/json_mapper/insert.h"
#include "mrs/database/query_rest_table_updater.h"
#include "mrs/interface/http_result.h"
#include "test_mrs_object_utils.h"

namespace {

using mysqlrouter::MySQLSession;

// Records every statement; answers the SELECT of an update with `row`.
class RecordingSession : public MySQLSession {
 public:
  void execute(const std::string &q) override { statements.push_back(q); }

  void query(const std::string &q, const ResultRowProcessor &processor,
             const FieldValidator &) override {
    statements.push_back(q);
    if (!row.empty() && q.rfind("SELECT", 0) == 0) {
      processor(ResultRow({row.c_str(), "1"}));
    }
  }

  std::unique_ptr<ResultRow> query_one(const std::string &q,
                                       const FieldValidator &) override {
    statements.push_back(q);
    return {};
  }

  uint64_t last_insert_id() noexcept override { return 7; }
  uint64_t affected_rows() noexcept override { return 1; }

  std::vector<std::string> statements;
  std::string row;  // the current row's JSON document, for an update
};

std::shared_ptr<mrs::database::entry::JsonMapping> object_metadata() {
  const int all = TableFlag::WITH_INSERT | TableFlag::WITH_UPDATE |
                  TableFlag::WITH_DELETE;
  return JsonMappingBuilder("mrstestdb", "actor", all)
      .field("id", "actor_id", "INT", FieldFlag::PRIMARY | FieldFlag::AUTO_INC)
      .field("name", "name", "VARCHAR(45)")
      .field("doc", "doc", "JSON")
      .field("born", "born", "DATETIME")
      .field("flag", "flag", "BIT(1)")
      .field("place", "place", "GEOMETRY")
      .field("amount", "amount", "DECIMAL(10,2)")
      .field("bin", "bin", "BINARY(16)")
      .field("fixed", "fixed", "INT", FieldFlag::WITH_NOUPDATE)
      .field_to_one("language",
                    ViewBuilder("language", all)
                        .field("id", "language_id", "INT",
                               FieldFlag::PRIMARY | FieldFlag::AUTO_INC)
                        .field("name", "name", "VARCHAR(20)"),
                    false, {{"language_id", "language_id"}})
      .field_to_many("films",
                     ViewBuilder("film", all)
                         .field("id", "film_id", "INT",
                                FieldFlag::PRIMARY | FieldFlag::AUTO_INC)
                         .field("title", "title", "VARCHAR(100)")
                         .field("meta", "meta", "JSON"),
                     false, {{"actor_id", "actor_id"}})
      .resolve();
}

// The current row an update reads (SELECT ... FOR UPDATE).
const char kCurrentRow[] =
    R"({"id": 1, "name": "a", "doc": {"k": 1}, "born": "2000-01-01 00:00:00",)"
    R"( "flag": true, "place": null, "amount": 1.5, "bin": "AAAA",)"
    R"( "fixed": 1, "language": {"id": 2, "name": "en"},)"
    R"( "films": [{"id": 3, "title": "t", "meta": null}]})";

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size < 1) return 0;
  static const auto object = object_metadata();
  const bool update = data[0] & 1;
  const std::string body(reinterpret_cast<const char *>(data + 1), size - 1);

  rapidjson::Document doc;
  doc.Parse(body.data(), body.size());
  if (doc.HasParseError() || !doc.IsObject()) return 0;  // a 400

  RecordingSession session;
  try {
    mrs::database::dv::JsonMappingUpdater updater(object, {});
    if (update) {
      session.row = kCurrentRow;
      mrs::database::PrimaryKeyColumnValues pk;
      pk["actor_id"] = mysqlrouter::sqlstring("1");
      updater.update(&session, pk, doc, false);
    } else {
      updater.insert(&session, doc);
    }
  } catch (const std::exception &) {
  } catch (const mrs::interface::HttpResult &) {
  }

  for (const auto &sql : session.statements) {
    const auto problem = mrsd::fuzz::sql_quoting_problem(sql);
    MRSD_FUZZ_CHECK(problem.empty(),
                    problem + "\n  sql: " + sql + "\n  body: " + body);
  }
  return 0;
}
