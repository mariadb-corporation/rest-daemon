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
// checks it and turns it into SQL (insert, update, upsert, the nested
// to-one and to-many rows). The first byte picks the operation and the
// object, the rest is the body:
// - bit 0: update (PUT) rather than insert (POST);
// - bit 1: with update, no current row, so an upsert inserts it;
// - bit 2: the owned object rather than the plain one (see targets()).
// A session that records the statements stands in for the server; for an
// update it returns a current row. (RowMergePatch is not fuzzed: it is an
// empty stub that is not built.)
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

using mrs::database::ObjectRowOwnership;
using mrs::database::entry::JsonMapping;

constexpr int all =
    TableFlag::WITH_INSERT | TableFlag::WITH_UPDATE | TableFlag::WITH_DELETE;

// A column of each type the mapper converts differently.
std::shared_ptr<JsonMapping> object_metadata() {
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

// Rows belong to the signed-in user in their owner column; the to-one is
// unnested, so its fields are written at the top level of the body.
std::shared_ptr<JsonMapping> owned_object_metadata() {
  return JsonMappingBuilder("mrstestdb", "note", all)
      .field("id", "note_id", "INT", FieldFlag::PRIMARY | FieldFlag::AUTO_INC)
      .field("owner", "owner_id", "BINARY(16)", FieldFlag::OWNER)
      .field("text", "text", "VARCHAR(100)")
      .field("hidden", "hidden", "INT", FieldFlag::WITH_NOCHECK)
      .field_to_one("author",
                    ViewBuilder("author", all)
                        .field("authorId", "author_id", "INT",
                               FieldFlag::PRIMARY | FieldFlag::AUTO_INC)
                        .field("authorName", "name", "VARCHAR(20)"),
                    true, {{"author_id", "author_id"}})
      .field_to_many("tags",
                     ViewBuilder("tag", all)
                         .field("id", "tag_id", "INT",
                                FieldFlag::PRIMARY | FieldFlag::AUTO_INC)
                         .field("tag", "tag", "VARCHAR(20)"),
                     false, {{"note_id", "note_id"}})
      .resolve();
}

// The current row an update reads (SELECT ... FOR UPDATE).
const char kCurrentRow[] =
    R"({"id": 1, "name": "a", "doc": {"k": 1}, "born": "2000-01-01 00:00:00",)"
    R"( "flag": true, "place": null, "amount": 1.5, "bin": "AAAA",)"
    R"( "fixed": 1, "language": {"id": 2, "name": "en"},)"
    R"( "films": [{"id": 3, "title": "t", "meta": null}]})";

const char kCurrentOwnedRow[] =
    R"({"id": 1, "owner": "MzMAAAAAAAAAAAAAAAAAAA==", "text": "a",)"
    R"( "hidden": 1, "authorId": 2, "authorName": "b",)"
    R"( "tags": [{"id": 3, "tag": "t"}]})";

// What an input runs against: the object, the signed-in user's ownership
// of its rows, the current row an update reads, and the primary key column.
struct Target {
  std::shared_ptr<JsonMapping> object;
  ObjectRowOwnership ownership;
  const char *current_row;
  const char *pk_column;
};

// [0]: the plain object; [1]: the owned one.
const Target *targets() {
  static const auto owned = owned_object_metadata();
  static const Target all_targets[] = {
      {object_metadata(), {}, kCurrentRow, "actor_id"},
      {owned,
       ObjectRowOwnership(
           owned, "owner_id",
           mysqlrouter::sqlstring("0x33330000000000000000000000000000")),
       kCurrentOwnedRow, "note_id"}};
  return all_targets;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size < 1) return 0;
  const bool update = data[0] & 1;
  const bool upsert = data[0] & 2;
  const Target &target = targets()[(data[0] >> 2) & 1];
  const std::string body(reinterpret_cast<const char *>(data + 1), size - 1);

  rapidjson::Document doc;
  doc.Parse(body.data(), body.size());
  if (doc.HasParseError() || !doc.IsObject()) return 0;  // a 400

  RecordingSession session;
  try {
    mrs::database::dv::JsonMappingUpdater updater(target.object,
                                                  target.ownership);
    if (update) {
      if (!upsert) session.row = target.current_row;
      mrs::database::PrimaryKeyColumnValues pk;
      pk[target.pk_column] = mysqlrouter::sqlstring("1");
      updater.update(&session, pk, doc, upsert);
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
