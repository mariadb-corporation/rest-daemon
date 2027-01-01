/*
 * Copyright (c) 2024, 2026, Oracle and/or its affiliates.
 * Copyright (c) 2026, 2027, MariaDB plc.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 2.0,
 * as published by the Free Software Foundation.
 *
 * This program is designed to work with certain software (including
 * but not limited to OpenSSL) that is licensed under separate terms,
 * as designated in a particular file or component or in included license
 * documentation.  The authors of MySQL and, with respect to its
 * modifications and additions, MariaDB plc hereby grant you an additional
 * permission to link the program and your derivative works with the
 * separately licensed software that they have either included with
 * the program or referenced in the documentation.
 *
 * This program is distributed in the hope that it will be useful,  but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See
 * the GNU General Public License, version 2.0, for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software Foundation, Inc.,
 * 51 Franklin St, Fifth Floor, Boston, MA 02110-1301 USA
 */

#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <vector>

#include "helper/expect_throw_msg.h"
#include "mock/mock_session.h"
#include "mrs/database/query_rest_table_updater.h"
#include "mrs/http/error.h"
#include "mrs/database/json_mapper/common.h"
#include "rapidjson/pointer.h"
#include "test_mrs_database_rest_table.h"
#include "test_mrs_object_utils.h"

using namespace mrs::database;
using namespace mrs::database::dv;

using testing::_;
using testing::Return;
using testing::StrictMock;
using testing::Test;
using namespace helper::json::sql;

// TODO - allow true/false for int (and convert to 1/0)
// TODO - allow omitting columns, which should insert as DEFAULT

inline std::string unescape(const std::string &s) {
  static std::vector<std::pair<std::string_view, std::string_view>> k_repl = {
      {"\\n", "\n"}, {"\\'", "'"},  {"\\\"", "\""}, {"\\Z", "Z"},
      {"\\r", "\r"}, {"\\b", "\b"}, {"\\\\", "\\"}};

  std::string out = s;
  for (const auto &r : k_repl) {
    out = str_replace(out, r.first, r.second);
  }
  return out;
}

#define EXPECT_UUID(value) EXPECT_EQ(16, unescape(value).size() - 2) << value

class JsonMappingUpdate : public DatabaseRestTableTest {
 public:
  void update_e(std::shared_ptr<JsonMapping> view,
                const PrimaryKeyColumnValues &pk, const std::string &input,
                const ObjectRowOwnership &row_owner = {}) {
    try {
      update(view, pk, input, row_owner);
    } catch (const JSONInputError &e) {
      ADD_FAILURE() << "UPDATE threw JSONInputError: " << e.what();
      throw;
    } catch (const DualityViewError &e) {
      ADD_FAILURE() << "UPDATE threw DualityViewError: " << e.what();
      throw;
    } catch (const MySQLError &e) {
      ADD_FAILURE() << "UPDATE threw MySQLError: " << e.what();
      throw;
    } catch (const std::runtime_error &e) {
      ADD_FAILURE() << "UPDATE threw runtime_error: " << e.what();
      throw;
    }
  }

  void update(std::shared_ptr<JsonMapping> view,
              const PrimaryKeyColumnValues &pk, const std::string &input,
              const ObjectRowOwnership &row_owner = {}) {
    JsonMappingUpdater dvu(view, row_owner);
    dvu.update(m_.get(), pk, make_json(input));
  }

  void expect_count(int count, const std::string &from) {
    SCOPED_TRACE(from);
    auto row = m_->query_one("SELECT COUNT(*) FROM mrstestdb." + from);
    EXPECT_EQ(std::to_string(count), std::string((*row)[0]));
  }

  std::string to_base64(const std::string &s) {
    auto row = m_->query_one("SELECT TO_BASE64(" + s + ")");
    return (*row)[0];
  }

  void test_update(std::shared_ptr<JsonMapping> view, const std::string &templ,
                   const PrimaryKeyColumnValues &pk, std::vector<int> &ids,
                   const ObjectRowOwnership &row_owner = {}) {
    std::string input, expected_output;
    process_template(templ, ids, &input, &expected_output);
    update(view, pk, input, row_owner);
  }

  void expect_update(std::shared_ptr<JsonMapping> view,
                     const std::string &templ, const PrimaryKeyColumnValues &pk,
                     std::vector<int> &ids) {
    std::string input, expected_output;
    process_template(templ, ids, &input, &expected_output);
    SCOPED_TRACE(input);

    update_e(view, pk, input, {});

    auto output = select_one(view, pk, {}, {}, false);
    EXPECT_EQ(pprint_json(expected_output), pprint_json(output));
  }
};

#define EXPECT_UPDATE(f, input, pk, ids) \
  do {                                   \
    SCOPED_TRACE("");                    \
    expect_update(f, input, pk, ids);    \
  } while (0)

TEST_F(JsonMappingUpdate, invalid_json) {
  auto root = JsonMappingBuilder("mrstestdb", "film", TableFlag::WITH_UPDATE)
                  .field("film_id", FieldFlag::AUTO_INC)
                  .field("title")
                  .field("release_year")
                  .resolve(m_.get());
  std::vector<int> ids;

  EXPECT_JSON_ERROR(test_update(root, "123", parse_pk("{\"film_id\": 8}"), ids),
                    "Invalid document in JSON input for table `film`");
  EXPECT_JSON_ERROR(
      test_update(root, "null", parse_pk("{\"film_id\": 8}"), ids),
      "Invalid document in JSON input for table `film`");
  EXPECT_JSON_ERROR(test_update(root, "[]", parse_pk("{\"film_id\": 8}"), ids),
                    "Invalid document in JSON input for table `film`");
}

TEST_F(JsonMappingUpdate, root_update) {
  auto root = JsonMappingBuilder("mrstestdb", "country", TableFlag::WITH_UPDATE)
                  .field("id", "country_id", FieldFlag::AUTO_INC)
                  .field("country")
                  .resolve(m_.get());

  SCOPED_TRACE(root->as_graphql());

  std::vector<int> ids;

  // no changes
  EXPECT_UPDATE(root, R"*({
    "id": 8,
    "country": "Australia"
  })*",
                parse_pk("{\"country_id\": 8}"), ids);

  // pk changed
  EXPECT_JSON_ERROR(test_update(root, R"*({
    "id": 10,
    "country": "Australia"
  })*",
                                parse_pk("{\"country_id\":8}"), ids),
                    "ID for table `country` cannot be changed");

  // pk omitted
  EXPECT_JSON_ERROR(test_update(root, R"*({
    "country": "Australia"
})*",
                                parse_pk("{\"country_id\":8}"), ids),
                    "ID for table `country` missing in JSON input");

  // value changed
  EXPECT_UPDATE(root, R"*({
    "id": 8,
    "country": "AUSTRALIA"
})*",
                parse_pk("{\"country_id\":8}"), ids);
}

TEST_F(JsonMappingUpdate, root_noupdate) {
  auto root = JsonMappingBuilder("mrstestdb", "country", TableFlag::WITH_INSERT)
                  .field("id", "country_id", FieldFlag::AUTO_INC)
                  .field("country")
                  .resolve(m_.get());

  auto root_field =
      JsonMappingBuilder("mrstestdb", "country",
                         TableFlag::WITH_UPDATE | TableFlag::WITH_NOCHECK)
          .field("id", "country_id", FieldFlag::AUTO_INC)
          .field("country", FieldFlag::WITH_NOUPDATE)
          .resolve(m_.get());

  SCOPED_TRACE(root->as_graphql());

  std::vector<int> ids;

  // no changes
  test_update(root, R"*({
    "id": 8,
    "country": "Australia"
  })*",
              parse_pk("{\"country_id\": 8}"), ids);

  test_update(root_field, R"*({
    "id": 8,
    "country": "Australia"
  })*",
              parse_pk("{\"country_id\": 8}"), ids);

  // pk changed
  EXPECT_JSON_ERROR(test_update(root, R"*({
    "id": 10,
    "country": "Australia"
  })*",
                                parse_pk("{\"country_id\":8}"), ids),
                    "ID for table `country` cannot be changed");
  EXPECT_JSON_ERROR(test_update(root_field, R"*({
    "id": 10,
    "country": "Australia"
  })*",
                                parse_pk("{\"country_id\":8}"), ids),
                    "ID for table `country` cannot be changed");

  // pk omitted
  EXPECT_JSON_ERROR(test_update(root, R"*({
    "country": "Australia"
})*",
                                parse_pk("{\"country_id\":8}"), ids),
                    "ID for table `country` cannot be changed");

  // value changed
  EXPECT_DUALITY_ERROR(
      test_update(root, R"*({
    "id": 8,
    "country": "AUSTRALIA"
})*",
                  parse_pk("{\"country_id\":8}"), ids),
      "JSON-Relational Duality View does not allow UPDATE for table `country`");

  EXPECT_DUALITY_ERROR(test_update(root_field, R"*({
    "id": 8,
    "country": "AUSTRALIA"
})*",
                                   parse_pk("{\"country_id\":8}"), ids),
                       "JSON-Relational Duality View does not allow UPDATE for field "
                       "\"country\" of table `country`");

  // noupdate field omitted (omit = no changes)
  test_update(root_field, R"*({
    "id": 8
})*",
              parse_pk("{\"country_id\":8}"), ids);
}

TEST_F(JsonMappingUpdate, child11_parent_noupdate) {
  auto root = JsonMappingBuilder("mrstestdb", "film", TableFlag::WITH_NOUPDATE)
                  .field("film_id", FieldFlag::AUTO_INC)
                  .field("title")
                  .field("release_year")
                  .field_to_one("language",
                                ViewBuilder("language", TableFlag::WITH_UPDATE)
                                    .field("language_id", FieldFlag::AUTO_INC)
                                    .field("name"),
                                false, {{"language_id", "language_id"}})
                  .resolve(m_.get());

  auto test_empty = R"*({
  "title": "AGENT TRUMAN",
  "film_id": 6,
  "language": {},
  "release_year": 2006
})*";
  auto test_duppk_nochanges = R"*({
  "title": "AGENT TRUMAN",
  "film_id": 6,
  "language": {
    "name": "French",
    "language_id": 5
  },
  "release_year": 2006
})*";
  auto test_duppk_changes = R"*({
  "title": "AGENT TRUMAN",
  "film_id": 6,
  "language": {
    "name": "FRENCH",
    "language_id": 5
  },
  "release_year": 2006
})*";
  auto test_newpk = R"*({
  "title": "AGENT TRUMAN",
  "film_id": 6,
  "language": {
    "name": "Swahili",
    "language_id": 100
  },
  "release_year": 2006
})*";
  auto test_nochanges = R"*({
  "title": "AGENT TRUMAN",
  "film_id": 6,
  "language": {
    "name": "English",
    "language_id": 1
  },
  "release_year": 2006
})*";
  auto test_changes_in_nested = R"*({
  "title": "AGENT TRUMAN",
  "film_id": 6,
  "language": {
    "name": "ENGLISH",
    "language_id": 1
  },
  "release_year": 2006
})*";

  // original:
  // {"title":"AGENT
  // TRUMAN","film_id":6,"language":{"name":"English","language_id":1},"release_year":2006}

  std::vector<int> ids;
  // language_id is a FK in the root, which is not updatable, despite language
  // being updatable
  EXPECT_DUALITY_ERROR(
      test_update(root, test_empty, parse_pk("{\"film_id\":6}"), ids),
      "JSON-Relational Duality View does not allow UPDATE for table `film`");
  EXPECT_DUALITY_ERROR(
      test_update(root, test_duppk_nochanges, parse_pk("{\"film_id\":6}"), ids),
      "JSON-Relational Duality View does not allow UPDATE for table `film`");
  EXPECT_DUALITY_ERROR(
      test_update(root, test_duppk_changes, parse_pk("{\"film_id\":6}"), ids),
      "JSON-Relational Duality View does not allow UPDATE for table `film`");
  EXPECT_DUALITY_ERROR(
      test_update(root, test_newpk, parse_pk("{\"film_id\":6}"), ids),
      "JSON-Relational Duality View does not allow UPDATE for table `film`");
  EXPECT_UPDATE(root, test_nochanges, parse_pk("{\"film_id\":6}"), ids);
  EXPECT_UPDATE(root, test_changes_in_nested, parse_pk("{\"film_id\":6}"), ids);
}

TEST_F(JsonMappingUpdate, child11) {
  auto root_noup =
      JsonMappingBuilder("mrstestdb", "film", TableFlag::WITH_UPDATE)
          .field("film_id", FieldFlag::AUTO_INC)
          .field("title")
          .field("release_year")
          .field_to_one("language",
                        ViewBuilder("language", TableFlag::WITH_NOUPDATE)
                            .field("language_id", FieldFlag::AUTO_INC)
                            .field("name"),
                        false, {{"language_id", "language_id"}})
          .resolve(m_.get());

  auto root_up =
      JsonMappingBuilder("mrstestdb", "film", TableFlag::WITH_UPDATE)
          .field("film_id", FieldFlag::AUTO_INC)
          .field("title")
          .field("release_year")
          .field_to_one("language",
                        ViewBuilder("language", TableFlag::WITH_UPDATE)
                            .field("language_id", FieldFlag::AUTO_INC)
                            .field("name"),
                        false, {{"language_id", "language_id"}})
          .resolve(m_.get());

  [[maybe_unused]] auto test_empty = R"*({
  "title": "AGENT TRUMAN",
  "film_id": 6,
  "language": {},
  "release_year": 2006
})*";
  [[maybe_unused]] auto test_duppk_nochanges = R"*({
  "title": "AGENT TRUMAN",
  "film_id": 6,
  "language": {
    "name": "French",
    "language_id": 5
  },
  "release_year": 2006
})*";
  [[maybe_unused]] auto test_duppk_changes = R"*({
  "title": "AGENT TRUMAN",
  "film_id": 6,
  "language": {
    "name": "FRENCH",
    "language_id": 5
  },
  "release_year": 2006
})*";
  [[maybe_unused]] auto test_newpk = R"*({
  "title": "AGENT TRUMAN",
  "film_id": 6,
  "language": {
    "name": "Swahili",
    "language_id": 100
  },
  "release_year": 2006
})*";
  [[maybe_unused]] auto test_nochanges = R"*({
  "title": "AGENT TRUMAN",
  "film_id": 6,
  "language": {
    "name": "English",
    "language_id": 1
  },
  "release_year": 2006
})*";
  [[maybe_unused]] auto test_changes = R"*({
  "title": "AGENT TRUMAN",
  "film_id": 6,
  "language": {
    "name": "ENGLISH",
    "language_id": 1
  },
  "release_year": 2006
})*";
}

std::shared_ptr<JsonMapping> make_root_1n(mysqlrouter::MySQLSession *session,
                                          int flags,
                                          bool child_autoinc = false) {
  return JsonMappingBuilder("mrstestdb", "root", TableFlag::WITH_UPDATE)
      .field("id", FieldFlag::AUTO_INC)
      .field("data", "data1")
      .field_to_many("children",
                     ViewBuilder("child_1n", flags)
                         .field("id", child_autoinc ? FieldFlag::AUTO_INC : 0)
                         .field("data"))
      .resolve(session);
}

constexpr const auto test_1n_add_nopk = R"*({
    "id": 10,
    "data" : "data1",
    "children": [
      {
        "id": 10,
        "data": "test child1"
      },
      {
        "id": 11,
        "data": "test child2"
      },
      {
        "data": "New Test"
      }
    ]
})*";

constexpr const auto test_1n_add_nopk_autoinc = R"*({
    "id": 10,
    "data" : "data1",
    "children": [
      {
        "id": 10,
        "data": "test child1"
      },
      {
        "id": 11,
        "data": "test child2"
      },
      {
        <<o:"id":12,>>
        "data": "New Test"
      }
    ]
})*";

constexpr const auto test_1n_add_duppk = R"*({
    "id": 10,
    "data" : "data1",
    "children": [
      {
        "id": 1
        <<o:,"data": "ref1n-1">>
      },
      {
        "id": 10,
        "data": "test child1"
      },
      {
        "id": 11,
        "data": "test child2"
      }
    ]
})*";

constexpr const auto test_1n_add_newpk = R"*({
    "id": 10,
    "data" : "data1",
    "children": [
      {
        "id": 10,
        "data": "test child1"
      },
      {
        "id": 11,
        "data": "test child2"
      },
      {
        "id": 100,
        "data": "data1"
      }
    ]
})*";

constexpr const auto test_1n_del = R"*({
    "id": 10,
    "data" : "data1",
    "children": [
      {
        "id": 10,
        "data": "test child1"
      }
    ]
})*";

constexpr const auto test_1n_upd = R"*({
    "id": 10,
    "data" : "data1",
    "children": [
      {
        "id": 10,
        "data": "TEST 1"
      },
      {
        "id": 11,
        "data": "TEST 2"
      }
    ]
})*";

constexpr const auto test_1n_upd_nop = R"*({
    "id": 10,
    "data" : "data1",
    "children": [
      {
        "id": 10,
        "data": "test child1"
      },
      {
        "id": 11,
        "data": "test child2"
      }
    ]
})*";

[[maybe_unused]] constexpr const auto test_1n_mix1 = "";

[[maybe_unused]] constexpr const auto test_1n_mix2 = "";

// TODO test for WITH UPDATE on indicidual columns

TEST_F(JsonMappingUpdate, child1n_none) {
  auto reset = [this]() {
    drop_schema();
    prepare(TestSchema::PLAIN);
  };

  reset();
  auto root = make_root_1n(m_.get(), TableFlag::WITH_NOCHECK);

  std::vector<int> ids{};

  EXPECT_JSON_ERROR(
      test_update(root, test_1n_add_nopk, parse_pk("{\"id\":10}"), ids),
      "ID for table `child_1n` missing in JSON input");
  reset();
  EXPECT_DUALITY_ERROR(
      test_update(root, test_1n_add_duppk, parse_pk("{\"id\":10}"), ids),
      "JSON-Relational Duality View does not allow INSERT for table `child_1n`");
  reset();
  EXPECT_DUALITY_ERROR(
      test_update(root, test_1n_add_newpk, parse_pk("{\"id\":10}"), ids),
      "JSON-Relational Duality View does not allow INSERT for table `child_1n`");
  reset();
  EXPECT_DUALITY_ERROR(
      test_update(root, test_1n_del, parse_pk("{\"id\":10}"), ids),
      "JSON-Relational Duality View does not allow DELETE for table `child_1n`");
  reset();
  EXPECT_DUALITY_ERROR(
      test_update(root, test_1n_upd, parse_pk("{\"id\":10}"), ids),
      "JSON-Relational Duality View does not allow UPDATE for table `child_1n`");
  reset();
  EXPECT_UPDATE(root, test_1n_upd_nop, parse_pk("{\"id\":10}"), ids);
}

TEST_F(JsonMappingUpdate, child1n_all) {
  auto reset = [this]() {
    drop_schema();
    prepare(TestSchema::PLAIN);
  };

  reset();
  auto root = make_root_1n(
      m_.get(), TableFlag::WITH_INSERT | TableFlag::WITH_UPDATE |
                    TableFlag::WITH_DELETE | TableFlag::WITH_NOCHECK);

  std::vector<int> ids;

  EXPECT_MYSQL_ERROR(
      test_update(root, test_1n_add_nopk, parse_pk("{\"id\":10}"), ids),
      "Field 'id' doesn't have a default value");
  reset();
  EXPECT_UPDATE(root, test_1n_add_duppk, parse_pk("{\"id\":10}"), ids);
  reset();
  EXPECT_UPDATE(root, test_1n_add_newpk, parse_pk("{\"id\":10}"), ids);
  reset();
  EXPECT_UPDATE(root, test_1n_del, parse_pk("{\"id\":10}"), ids);
  reset();
  EXPECT_UPDATE(root, test_1n_upd, parse_pk("{\"id\":10}"), ids);
  reset();
  EXPECT_UPDATE(root, test_1n_upd_nop, parse_pk("{\"id\":10}"), ids);
}

TEST_F(JsonMappingUpdate, child1n) {
  auto reset = [this]() {
    drop_schema();
    prepare(TestSchema::PLAIN);
  };

  reset();

  auto root_i =
      make_root_1n(m_.get(), TableFlag::WITH_INSERT | TableFlag::WITH_NOCHECK);
  auto root_d =
      make_root_1n(m_.get(), TableFlag::WITH_DELETE | TableFlag::WITH_NOCHECK);
  auto root_u =
      make_root_1n(m_.get(), TableFlag::WITH_UPDATE | TableFlag::WITH_NOCHECK);

  std::vector<int> ids;
  EXPECT_MYSQL_ERROR(
      test_update(root_i, test_1n_add_nopk, parse_pk("{\"id\":10}"), ids),
      "Field 'id' doesn't have a default value");
  reset();
  EXPECT_MYSQL_ERROR(
      test_update(root_i, test_1n_add_duppk, parse_pk("{\"id\":10}"), ids),
      "Duplicate entry '1' for key");
  reset();
  EXPECT_UPDATE(root_i, test_1n_add_newpk, parse_pk("{\"id\":10}"), ids);
  reset();
  EXPECT_DUALITY_ERROR(
      test_update(root_i, test_1n_del, parse_pk("{\"id\":10}"), ids),
      "JSON-Relational Duality View does not allow DELETE for table `child_1n`");
  reset();
  EXPECT_DUALITY_ERROR(
      test_update(root_i, test_1n_upd, parse_pk("{\"id\":10}"), ids),
      "JSON-Relational Duality View does not allow UPDATE for table `child_1n`");
  reset();
  EXPECT_UPDATE(root_i, test_1n_upd_nop, parse_pk("{\"id\":10}"), ids);
  reset();

  EXPECT_JSON_ERROR(
      test_update(root_d, test_1n_add_nopk, parse_pk("{\"id\":10}"), ids),
      "ID for table `child_1n` missing in JSON input");
  reset();
  EXPECT_DUALITY_ERROR(
      test_update(root_d, test_1n_add_duppk, parse_pk("{\"id\":10}"), ids),
      "JSON-Relational Duality View does not allow INSERT for table `child_1n`");
  reset();
  EXPECT_DUALITY_ERROR(
      test_update(root_d, test_1n_add_newpk, parse_pk("{\"id\":10}"), ids),
      "JSON-Relational Duality View does not allow INSERT for table `child_1n`");
  reset();
  EXPECT_UPDATE(root_d, test_1n_del, parse_pk("{\"id\":10}"), ids);
  reset();
  EXPECT_DUALITY_ERROR(
      test_update(root_d, test_1n_upd, parse_pk("{\"id\":10}"), ids),
      "JSON-Relational Duality View does not allow UPDATE for table `child_1n`");
  reset();
  EXPECT_UPDATE(root_d, test_1n_upd_nop, parse_pk("{\"id\":10}"), ids);
  reset();

  EXPECT_JSON_ERROR(
      test_update(root_u, test_1n_add_nopk, parse_pk("{\"id\":10}"), ids),
      "ID for table `child_1n` missing in JSON input");
  reset();
  EXPECT_UPDATE(root_u, test_1n_add_duppk, parse_pk("{\"id\":10}"), ids);
  // XXX check that 1 was stolen
  reset();
  EXPECT_DUALITY_ERROR(
      test_update(root_u, test_1n_add_newpk, parse_pk("{\"id\":10}"), ids),
      "JSON-Relational Duality View does not allow INSERT for table `child_1n`");
  reset();
  EXPECT_UPDATE(root_u, test_1n_del, parse_pk("{\"id\":10}"), ids);
  // XXX check abandoned
  reset();
  EXPECT_UPDATE(root_u, test_1n_upd, parse_pk("{\"id\":10}"), ids);
  reset();
  EXPECT_UPDATE(root_u, test_1n_upd_nop, parse_pk("{\"id\":10}"), ids);
  reset();
}

TEST_F(JsonMappingUpdate, child1n_noupdate) {
  auto reset = [this]() {
    drop_schema();
    prepare(TestSchema::PLAIN);
  };

  reset();

  auto root_di =
      make_root_1n(m_.get(), TableFlag::WITH_INSERT | TableFlag::WITH_DELETE |
                                 TableFlag::WITH_NOCHECK);

  std::vector<int> ids;

  EXPECT_MYSQL_ERROR(
      test_update(root_di, test_1n_add_duppk, parse_pk("{\"id\":10}"), ids),
      "Duplicate entry '1' for key");
  reset();
  EXPECT_UPDATE(root_di, test_1n_add_newpk, parse_pk("{\"id\":10}"), ids);
  reset();
  EXPECT_UPDATE(root_di, test_1n_del, parse_pk("{\"id\":10}"), ids);
  reset();
  EXPECT_DUALITY_ERROR(
      test_update(root_di, test_1n_upd, parse_pk("{\"id\":10}"), ids),
      "JSON-Relational Duality View does not allow UPDATE for table `child_1n`");
  reset();
  EXPECT_UPDATE(root_di, test_1n_upd_nop, parse_pk("{\"id\":10}"), ids);
}

TEST_F(JsonMappingUpdate, child1n_noinsert) {
  auto reset = [this]() {
    drop_schema();
    prepare(TestSchema::PLAIN);
  };

  reset();

  auto root_du =
      make_root_1n(m_.get(), TableFlag::WITH_UPDATE | TableFlag::WITH_DELETE |
                                 TableFlag::WITH_NOCHECK);

  std::vector<int> ids;
  // steals
  EXPECT_UPDATE(root_du, test_1n_add_duppk, parse_pk("{\"id\":10}"), ids);
  reset();
  EXPECT_DUALITY_ERROR(
      test_update(root_du, test_1n_add_newpk, parse_pk("{\"id\":10}"), ids),
      "JSON-Relational Duality View does not allow INSERT for table `child_1n`");
  reset();
  EXPECT_UPDATE(root_du, test_1n_del, parse_pk("{\"id\":10}"), ids);
  reset();
  EXPECT_UPDATE(root_du, test_1n_upd, parse_pk("{\"id\":10}"), ids);
  reset();
  EXPECT_UPDATE(root_du, test_1n_upd_nop, parse_pk("{\"id\":10}"), ids);
}

TEST_F(JsonMappingUpdate, child1n_nodelete) {
  auto reset = [this]() {
    drop_schema();
    prepare(TestSchema::PLAIN);
  };

  reset();

  auto root_ui =
      make_root_1n(m_.get(), TableFlag::WITH_INSERT | TableFlag::WITH_UPDATE |
                                 TableFlag::WITH_NOCHECK);

  std::vector<int> ids;
  EXPECT_UPDATE(root_ui, test_1n_add_duppk, parse_pk("{\"id\":10}"), ids);
  reset();
  EXPECT_UPDATE(root_ui, test_1n_add_newpk, parse_pk("{\"id\":10}"), ids);
  reset();
  // abandons
  EXPECT_UPDATE(root_ui, test_1n_del, parse_pk("{\"id\":10}"), ids);
  reset();
  EXPECT_UPDATE(root_ui, test_1n_upd, parse_pk("{\"id\":10}"), ids);
  reset();
  EXPECT_UPDATE(root_ui, test_1n_upd_nop, parse_pk("{\"id\":10}"), ids);
}

TEST_F(JsonMappingUpdate, child1n_autoinc) {
  auto reset = [this]() {
    drop_schema();
    prepare(TestSchema::AUTO_INC);
  };

  reset();

  auto root_i = make_root_1n(
      m_.get(), TableFlag::WITH_INSERT | TableFlag::WITH_NOCHECK, true);

  std::vector<int> ids;
  EXPECT_UPDATE(root_i, test_1n_add_nopk_autoinc, parse_pk("{\"id\":10}"), ids);
  reset();
  EXPECT_MYSQL_ERROR(
      test_update(root_i, test_1n_add_duppk, parse_pk("{\"id\":10}"), ids),
      "Duplicate entry '1' for key");
  reset();
  EXPECT_UPDATE(root_i, test_1n_add_newpk, parse_pk("{\"id\":10}"), ids);
  reset();
  EXPECT_DUALITY_ERROR(
      test_update(root_i, test_1n_del, parse_pk("{\"id\":10}"), ids),
      "JSON-Relational Duality View does not allow DELETE for table `child_1n`");
  reset();
  EXPECT_DUALITY_ERROR(
      test_update(root_i, test_1n_upd, parse_pk("{\"id\":10}"), ids),
      "JSON-Relational Duality View does not allow UPDATE for table `child_1n`");
  reset();
  EXPECT_UPDATE(root_i, test_1n_upd_nop, parse_pk("{\"id\":10}"), ids);
  reset();
}

namespace {

constexpr int k_all =
    TableFlag::WITH_INSERT | TableFlag::WITH_UPDATE | TableFlag::WITH_DELETE;

// root with a list of children, which have a list each
std::shared_ptr<JsonMapping> make_root_1n_1n(mysqlrouter::MySQLSession *session,
                                             int child_flags,
                                             int grandchild_flags) {
  return JsonMappingBuilder("mrstestdb", "root", k_all)
      .field("id", FieldFlag::AUTO_INC)
      .field("data", "data1")
      .field_to_many(
          "children",
          ViewBuilder("child_1n", child_flags)
              .field("id", FieldFlag::AUTO_INC)
              .field("data")
              .field_to_many("items",
                             ViewBuilder("child_1n_1n", grandchild_flags)
                                 .field("id", FieldFlag::AUTO_INC)
                                 .field("data")))
      .resolve(session);
}

}  // namespace

TEST_F(JsonMappingUpdate, deep_nested) {
  prepare(TestSchema::AUTO_INC);
  auto root = make_root_1n_1n(m_.get(), k_all, k_all);
  const auto pk = parse_pk(R"*({"id":9})*");
  std::vector<int> ids;

  // changed, added and removed rows on each level, with new rows in new rows
  EXPECT_UPDATE(root, R"*({
    "id": 9,
    "data": "HELLO",
    "children": [
      {"id": 4, "data": "REF1N-4", "items": [
        {"id": 31, "data": "1N1N-2"},
        {<<o:"id": 33,>> "data": "new"}
      ]},
      {"id": 5, "data": "ref1n-5", "items": []},
      {<<o:"id": 12,>> "data": "new child", "items": [
        {<<o:"id": 34,>> "data": "newest"}
      ]}
    ]
  })*",
                pk, ids);
  expect_count(0, "child_1n WHERE id = 6");
  expect_count(0, "child_1n_1n WHERE id IN (30, 32)");

  // a row goes to another list of the document, whose old parent is removed
  EXPECT_UPDATE(root, R"*({
    "id": 9,
    "data": "HELLO",
    "children": [
      {"id": 5, "data": "ref1n-5", "items": [
        {"id": 31, "data": "moved"}
      ]}
    ]
  })*",
                pk, ids);
  expect_count(0, "child_1n_1n WHERE id IN (33, 34)");

  // a row with rows of its own is taken from another document
  m_->execute("INSERT INTO mrstestdb.child_1n_1n VALUES (40, 'a', 1)");
  m_->execute("INSERT INTO mrstestdb.child_1n_1n VALUES (41, 'b', 1)");
  EXPECT_UPDATE(root, R"*({
    "id": 9,
    "data": "HELLO",
    "children": [
      {"id": 1, "data": "ref1n-1", "items": [
        {"id": 41, "data": "B"}
      ]}
    ]
  })*",
                pk, ids);
  expect_count(0, "child_1n_1n WHERE id IN (31, 40)");
  expect_count(1, "child_1n WHERE root_id = 1");

  // omitted lists stay as they are
  test_update(root, R"*({"id": 9, "data": "x"})*", pk, ids);
  expect_count(1, "child_1n WHERE root_id = 9");
}

TEST_F(JsonMappingUpdate, deep_nested_delete) {
  const auto pk = parse_pk(R"*({"id":9})*");
  const auto input = R"*({
    "id": 9,
    "data": "hello",
    "children": [{"id": 5, "data": "ref1n-5", "items": []}]
  })*";
  std::vector<int> ids;

  // NODELETE: the rows are kept, without a parent
  prepare(TestSchema::AUTO_INC);
  EXPECT_UPDATE(make_root_1n_1n(m_.get(), TableFlag::WITH_UPDATE, k_all), input,
                pk, ids);
  expect_count(2, "child_1n WHERE id IN (4, 6) AND root_id IS NULL");
  expect_count(3, "child_1n_1n WHERE child_1n_id IS NOT NULL");

  reset_test();
  prepare(TestSchema::AUTO_INC);
  EXPECT_UPDATE(make_root_1n_1n(m_.get(), k_all, TableFlag::WITH_UPDATE), input,
                pk, ids);
  expect_count(0, "child_1n WHERE id IN (4, 6)");
  expect_count(3, "child_1n_1n WHERE child_1n_id IS NULL");

  // neither may be deleted nor changed
  reset_test();
  prepare(TestSchema::AUTO_INC);
  EXPECT_DUALITY_ERROR(
      test_update(make_root_1n_1n(m_.get(), k_all, 0), input, pk, ids),
      "does not allow DELETE for a referenced table");
  EXPECT_DUALITY_ERROR(
      test_update(make_root_1n_1n(m_.get(), TableFlag::WITH_INSERT, k_all),
                  input, pk, ids),
      "does not allow DELETE for table `child_1n`");

  // a foreign key that cannot be NULL
  m_->execute(
      "ALTER TABLE mrstestdb.child_1n_1n MODIFY child_1n_id INT NOT NULL");
  EXPECT_DUALITY_ERROR(
      test_update(make_root_1n_1n(m_.get(), k_all, TableFlag::WITH_UPDATE),
                  input, pk, ids),
      "does not allow DELETE for table `child_1n_1n`");
}

TEST_F(JsonMappingUpdate, to_one) {
  prepare(TestSchema::AUTO_INC);
  const auto make_root = [&](int flags, bool unnest) {
    return JsonMappingBuilder("mrstestdb", "root", TableFlag::WITH_UPDATE)
        .field("id", FieldFlag::AUTO_INC)
        .field("data", "data1")
        .field_to_one("child",
                      ViewBuilder("child_11", flags)
                          .field("childId", "id", FieldFlag::AUTO_INC)
                          .field("childData", "data"),
                      unnest)
        .resolve(m_.get());
  };
  const auto pk = parse_pk(R"*({"id":9})*");
  std::vector<int> ids;

  // read-only: another row may be referenced, with its own values
  auto root = make_root(0, false);
  EXPECT_UPDATE(root, R"*({"id": 9, "data": "hello",
    "child": {"childId": 20, "childData": "ref11-1"}})*",
                pk, ids);
  EXPECT_DUALITY_ERROR(test_update(root, R"*({"id": 9, "data": "hello",
    "child": {"childId": 21, "childData": "changed"}})*",
                                   pk, ids),
                       "does not allow UPDATE for table `child_11`");
  EXPECT_JSON_ERROR(test_update(root, R"*({"id": 9, "data": "hello",
    "child": {"childId": 99, "childData": "x"}})*",
                                pk, ids),
                    "Row of table `child_11` does not exist");

  // no reference, and then a new row, with and without its key
  EXPECT_UPDATE(root, R"*({"id": 9, "data": "hello",
    "child": <<i:null>><<o:{}>>})*",
                pk, ids);
  root = make_root(TableFlag::WITH_INSERT, false);
  EXPECT_UPDATE(root, R"*({"id": 9, "data": "hello",
    "child": {"childId": 50, "childData": "new"}})*",
                pk, ids);
  EXPECT_UPDATE(root, R"*({"id": 9, "data": "hello",
    "child": {<<o:"childId": 51,>> "childData": "newer"}})*",
                pk, ids);

  // the same, with the values of the object among those of the root
  root = make_root(TableFlag::WITH_UPDATE, true);
  EXPECT_UPDATE(root, R"*({"id": 9, "data": "hello",
    "childId": 51, "childData": "NEWER"})*",
                pk, ids);
  EXPECT_UPDATE(root, R"*({"id": 9, "data": "hello",
    "childId": 20, "childData": "ref11-1"})*",
                pk, ids);
  EXPECT_UPDATE(root, R"*({"id": 9, "data": "hello"})*", pk, ids);
  expect_count(1, "root WHERE id = 9 AND child_11_id IS NULL");
  EXPECT_JSON_ERROR(test_update(root, R"*({"id": 9, "data": "hello",
    "childData": "which one"})*",
                                pk, ids),
                    "ID for table `child_11` missing in JSON input");
}

// The join table's key is not in the document: it comes from the root and from
// the nested object.
TEST_F(JsonMappingUpdate, many_to_many) {
  prepare(TestSchema::AUTO_INC);
  auto root =
      JsonMappingBuilder("mrstestdb", "root", TableFlag::WITH_UPDATE)
          .field("id", FieldFlag::AUTO_INC)
          .field("data", "data1")
          .field_to_many(
              "children",
              ViewBuilder("child_nm_join",
                          TableFlag::WITH_INSERT | TableFlag::WITH_DELETE)
                  .field_to_one("child", ViewBuilder("child_nm",
                                                     TableFlag::WITH_INSERT |
                                                         TableFlag::WITH_UPDATE)
                                             .field("id", FieldFlag::AUTO_INC)
                                             .field("data")))
          .resolve(m_.get(), true);
  const auto pk = parse_pk(R"*({"id":9})*");
  std::vector<int> ids;

  EXPECT_UPDATE(root, R"*({
    "id": 9,
    "data": "hello",
    "children": [
      {"child": {"id": 1, "data": "DATA1"}},
      {"child": {"id": 3, "data": "changed"}},
      {"child": {<<o:"id": 4,>> "data": "new"}}
    ]
  })*",
                pk, ids);
  expect_count(3, "child_nm_join WHERE root_id = 9");
  // only the link to it was removed
  expect_count(1, "child_nm WHERE id = 2");

  EXPECT_JSON_ERROR(test_update(root, R"*({
    "id": 9,
    "data": "hello",
    "children": [
      {"child": {"id": 1, "data": "DATA1"}},
      {"child": {"id": 1, "data": "DATA1"}}
    ]
  })*",
                                pk, ids),
                    "Duplicate keys in \"children\"");
}

TEST_F(JsonMappingUpdate, same_row_twice) {
  prepare(TestSchema::CYCLE);
  auto root =
      JsonMappingBuilder("mrstestdb", "person", TableFlag::WITH_UPDATE)
          .field("id")
          .field("name")
          .field_to_many(
              "children",
              ViewBuilder("person", TableFlag::WITH_UPDATE)
                  .field("id")
                  .field("name")
                  .field_to_one("parent",
                                ViewBuilder("person", TableFlag::WITH_UPDATE)
                                    .field("id")
                                    .field("name")))
          .resolve(m_.get(), true);
  const auto pk = parse_pk(R"*({"id":1})*");
  std::vector<int> ids;

  // the same change, or one of them only, is fine
  EXPECT_UPDATE(root, R"*({"id": 1, "name": "R", "children": [
    {"id": 2, "name": "Child1", "parent": {"id": 1, "name": "R"}}]})*",
                pk, ids);
  EXPECT_UPDATE(root, R"*({"id": 1, "name": "R2", "children": [
    {"id": 2, "name": "Child1", "parent": {"id": 1, "name":
      <<i:"R">><<o:"R2">>}}]})*",
                pk, ids);
  EXPECT_JSON_ERROR(test_update(root, R"*({"id": 1, "name": "A", "children": [
    {"id": 2, "name": "Child1", "parent": {"id": 1, "name": "B"}}]})*",
                                pk, ids),
                    "Different values for the same row of table `person`");
}

TEST_F(JsonMappingUpdate, hidden_key) {
  prepare(TestSchema::AUTO_INC);
  auto root =
      JsonMappingBuilder("mrstestdb", "root", TableFlag::WITH_UPDATE)
          .field("id", FieldFlag::AUTO_INC)
          .field("data", "data1")
          .field_to_many("children", ViewBuilder("child_1n", k_all)
                                         .field("id", FieldFlag::AUTO_INC |
                                                          FieldFlag::DISABLED)
                                         .field("data"))
          .resolve(m_.get());
  const auto pk = parse_pk(R"*({"id":10})*");
  std::vector<int> ids;

  EXPECT_UPDATE(root, R"*({"id": 10, "data": "changed",
    "children": [{"data": "test child1"}, {"data": "test child2"}]})*",
                pk, ids);
  EXPECT_DUALITY_ERROR(test_update(root, R"*({"id": 10, "data": "changed",
    "children": [{"data": "test child1"}]})*",
                                   pk, ids),
                       "does not have the key of table `child_1n`");
}

// The rows of a nested table do not have the owner column of the root.
TEST_F(JsonMappingUpdate, nested_rows_of_an_owned_row) {
  prepare(TestSchema::AUTO_INC);
  auto root =
      JsonMappingBuilder("mrstestdb", "root", k_all)
          .field("id", FieldFlag::AUTO_INC)
          .field("data", "data1")
          .field("owner", "owner_id", "BINARY(16)", FieldFlag::OWNER)
          .field_to_many("children", ViewBuilder("child_1n", k_all)
                                         .field("id", FieldFlag::AUTO_INC)
                                         .field("data"))
          .resolve(m_.get());
  const ObjectRowOwnership owner(
      root, "owner_id",
      mysqlrouter::sqlstring("0x11110000000000000000000000000000"));
  const auto pk = parse_pk(R"*({"id":9})*");
  std::vector<int> ids;

  // changed, new, taken from another document of the user, and removed rows
  test_update(root, R"*({"id": 9, "data": "x", "children": [
    {"id": 4, "data": "changed"}, {"id": 6, "data": "ref1n-6"}, {"data": "new"},
    {"id": 1, "data": "taken"}]})*",
              pk, ids, owner);
  expect_count(3,
               "child_1n WHERE root_id = 9 AND data IN "
               "('changed', 'new', 'taken')");
  expect_count(0, "child_1n WHERE id = 5");

  // not from a document of someone else
  EXPECT_THROW(test_update(root, R"*({"id": 9, "data": "x", "children": [
    {"id": 3, "data": "taken"}]})*",
                           pk, ids, owner),
               mrs::http::Error);
  expect_count(1, "child_1n WHERE id = 3 AND root_id = 4");
}

// A client may write a key in another way than it is stored.
TEST_F(JsonMappingUpdate, key_written_differently) {
  prepare(TestSchema::AUTO_INC);
  m_->execute("DELETE FROM mrstestdb.child_1n_1n");
  const auto pk = parse_pk(R"*({"id":9})*");
  std::vector<int> ids;

  auto root =
      JsonMappingBuilder("mrstestdb", "root", TableFlag::WITH_UPDATE)
          .field("id", FieldFlag::AUTO_INC)
          .field("data", "data1")
          .field_to_many("children", ViewBuilder("child_1n", k_all)
                                         .field("id", FieldFlag::AUTO_INC)
                                         .field("data"))
          .resolve(m_.get());
  test_update(root, R"*({"id": 9, "data": "hello", "children": [
    {"id": "4", "data": "changed"}, {"id": "5", "data": "ref1n-5"}]})*",
              pk, ids);
  expect_count(1, "child_1n WHERE id = 4 AND data = 'changed' AND root_id = 9");
  expect_count(1, "child_1n WHERE id = 5 AND root_id = 9");
  expect_count(0, "child_1n WHERE id = 6");

  m_->execute(
      "CREATE TABLE mrstestdb.tag (code VARCHAR(10) COLLATE "
      "utf8mb4_general_ci PRIMARY KEY, note TEXT, root_id INT, other_id INT, "
      "FOREIGN KEY (root_id) REFERENCES mrstestdb.root (id))");
  m_->execute(
      "INSERT INTO mrstestdb.tag VALUES ('abc', 'a', 9, NULL), "
      "('def', 'd', 9, NULL), ('ghi', 'g', 9, NULL)");
  const auto make_tags = [] {
    return ViewBuilder("tag", k_all)
        .field("code")
        .field("note")
        .column("root_id")
        .column("other_id");
  };
  root = JsonMappingBuilder("mrstestdb", "root", TableFlag::WITH_UPDATE)
             .field("id", FieldFlag::AUTO_INC)
             .field("data", "data1")
             .field_to_many("tags", make_tags(), false, {{"id", "root_id"}})
             .field_to_many("others", make_tags(), false, {{"id", "other_id"}})
             .resolve(m_.get());
  // ghi is still needed by the other list
  test_update(root, R"*({"id": 9, "data": "hello",
    "tags": [{"code": "ABC", "note": "changed"}],
    "others": [{"code": "GHI", "note": "g"}]})*",
              pk, ids);
  expect_count(1, "tag WHERE code = 'abc' AND note='changed' AND root_id = 9");
  expect_count(0, "tag WHERE code = 'def'");
  expect_count(1, "tag WHERE code = 'ghi' AND root_id IS NULL AND other_id=9");
}

// Two lists of the same table, with a foreign key each
TEST_F(JsonMappingUpdate, two_lists_of_a_table) {
  prepare(TestSchema::AUTO_INC);
  m_->execute(
      "CREATE TABLE mrstestdb.player (id INT PRIMARY KEY, home_id INT, "
      "away_id INT)");
  m_->execute(
      "INSERT INTO mrstestdb.player VALUES (1, 9, NULL), (2, 9, 9), "
      "(3, 9, NULL)");
  const auto make_players = [](int flags) {
    return ViewBuilder("player", flags)
        .field("id")
        .column("home_id")
        .column("away_id");
  };
  const auto make_root = [&](int flags) {
    return JsonMappingBuilder("mrstestdb", "root", TableFlag::WITH_UPDATE)
        .field("id", FieldFlag::AUTO_INC)
        .field_to_many("home", make_players(flags), false, {{"id", "home_id"}})
        .field_to_many("away", make_players(flags), false, {{"id", "away_id"}})
        .resolve(m_.get());
  };
  const auto pk = parse_pk(R"*({"id":9})*");
  std::vector<int> ids;
  // 1 moves, 2 is in the other list as before, 3 is removed
  const auto input =
      R"*({"id": 9, "home": [], "away": [{"id": 1}, {"id": 2}]})*";

  EXPECT_DUALITY_ERROR(
      test_update(make_root(TableFlag::WITH_DELETE), input, pk, ids),
      "does not allow");
  test_update(make_root(k_all), input, pk, ids);
  expect_count(2, "player WHERE home_id IS NULL AND away_id = 9");
  expect_count(2, "player");
}

// The document has the foreign key of the nested rows as well.
TEST_F(JsonMappingUpdate, visible_link) {
  prepare(TestSchema::AUTO_INC);
  m_->execute("DELETE FROM mrstestdb.child_1n_1n");
  auto root =
      JsonMappingBuilder("mrstestdb", "root", TableFlag::WITH_UPDATE)
          .field("id", FieldFlag::AUTO_INC)
          .field("data", "data1")
          .field_to_many("children", ViewBuilder("child_1n", k_all)
                                         .field("id", FieldFlag::AUTO_INC)
                                         .field("data")
                                         .field("rootId", "root_id"))
          .resolve(m_.get());
  const auto pk = parse_pk(R"*({"id":9})*");
  std::vector<int> ids;
  const auto refused = [&](const std::string &row) {
    EXPECT_JSON_ERROR(
        test_update(
            root, R"*({"id": 9, "data": "hello", "children": [)*" + row + "]}",
            pk, ids),
        "Value for column `root_id` of table `child_1n` does not match");
  };
  refused(R"*({"data": "new", "rootId": 4})*");
  refused(R"*({"id": 4, "data": "ref1n-4", "rootId": 4})*");
  refused(R"*({"id": 4, "data": "ref1n-4", "rootId": null})*");
  refused(R"*({"id": 1, "data": "ref1n-1", "rootId": 4})*");

  // unchanged, new, and moved with the old and the new parent
  test_update(root, R"*({"id": 9, "data": "hello", "children": [
    {"id": 4, "data": "ref1n-4", "rootId": 9},
    {"data": "new", "rootId": 9}, {"data": "new", "rootId": null},
    {"data": "new"},
    {"id": 1, "data": "ref1n-1", "rootId": 1},
    {"id": 2, "data": "ref1n-2", "rootId": 9}]})*",
              pk, ids);
  expect_count(6, "child_1n WHERE root_id = 9");
}

// The foreign key references a unique key that is not the primary one.
TEST_F(JsonMappingUpdate, link_to_unique_key) {
  prepare(TestSchema::AUTO_INC);
  m_->execute(
      "CREATE TABLE mrstestdb.team (id INT AUTO_INCREMENT PRIMARY KEY, code "
      "VARCHAR(10) UNIQUE)");
  m_->execute(
      "CREATE TABLE mrstestdb.driver (id INT AUTO_INCREMENT PRIMARY KEY, name "
      "VARCHAR(10), team_code VARCHAR(10), FOREIGN KEY (team_code) REFERENCES "
      "mrstestdb.team (code))");
  m_->execute("INSERT INTO mrstestdb.team VALUES (1, 'A'), (2, 'B')");
  m_->execute(
      "INSERT INTO mrstestdb.driver VALUES (1, 'a', 'A'), (2, 'b', 'B')");
  auto root =
      JsonMappingBuilder("mrstestdb", "team", k_all)
          .field("id", FieldFlag::AUTO_INC)
          .field("code")
          .field_to_many("drivers", ViewBuilder("driver", k_all)
                                        .field("id", FieldFlag::AUTO_INC)
                                        .field("name"))
          .resolve(m_.get());
  std::vector<int> ids;
  test_update(root, R"*({"id": 1, "code": "A", "drivers": [
    {"name": "new"}, {"id": 2, "name": "b"}]})*",
              parse_pk(R"*({"id":1})*"), ids);
  expect_count(2, "driver WHERE team_code = 'A' AND name IN ('new', 'b')");
  expect_count(2, "driver");

  JsonMappingUpdater(root).insert(
      m_.get(), make_json(R"*({"code": "C", "drivers": [{"name": "c"}]})*"));
  expect_count(1, "driver WHERE team_code = 'C'");
}

// The nested table is the one with the owner.
TEST_F(JsonMappingUpdate, nested_rows_of_another_user) {
  prepare(TestSchema::AUTO_INC);
  m_->execute(
      "CREATE TABLE mrstestdb.note (id INT PRIMARY KEY, txt TEXT, owner_id "
      "BINARY(16), reply_to INT)");
  m_->execute(
      "INSERT INTO mrstestdb.note VALUES "
      "(1, 'a', 0x11110000000000000000000000000000, NULL), "
      "(2, 'mine', 0x11110000000000000000000000000000, 1), "
      "(3, 'theirs', 0x22220000000000000000000000000000, 1)");
  const auto make_root = [&](int flags) {
    return JsonMappingBuilder("mrstestdb", "note", k_all)
        .field("id")
        .field("txt")
        .field("owner", "owner_id", "BINARY(16)", FieldFlag::OWNER)
        .field_to_many("replies",
                       ViewBuilder("note", flags)
                           .field("id")
                           .field("txt")
                           .column("owner_id")
                           .column("reply_to"),
                       false, {{"id", "reply_to"}})
        .resolve(m_.get());
  };
  const auto pk = parse_pk(R"*({"id":1})*");
  std::vector<int> ids;
  for (const int flags : {int(TableFlag::WITH_UPDATE), k_all}) {
    m_->execute("UPDATE mrstestdb.note SET reply_to = 1 WHERE id = 2");
    const auto root = make_root(flags);
    const ObjectRowOwnership owner(
        root, "owner_id",
        mysqlrouter::sqlstring("0x11110000000000000000000000000000"));
    for (const auto *replies :
         {R"*([])*",
          R"*([{"id": 2, "txt": "mine"}, {"id": 3, "txt": "changed"}])*"}) {
      SCOPED_TRACE(replies);
      m_->execute("START TRANSACTION");
      EXPECT_THROW(
          test_update(root,
                      std::string(R"*({"id": 1, "txt": "a", "replies": )*") +
                          replies + "}",
                      pk, ids, owner),
          mrs::http::Error);
      m_->execute("ROLLBACK");
    }
    test_update(root, R"*({"id": 1, "txt": "a", "replies": [
      {"id": 3, "txt": "theirs"}]})*",
                pk, ids, owner);
    expect_count(1, "note WHERE reply_to = 1");
  }
}

// A nested object without its key: what it has nested counts as well.
TEST_F(JsonMappingUpdate, hidden_key_of_an_object) {
  prepare(TestSchema::AUTO_INC);
  m_->execute("CREATE TABLE mrstestdb.addr (id INT PRIMARY KEY, city TEXT)");
  m_->execute(
      "CREATE TABLE mrstestdb.sponsor (id INT PRIMARY KEY, name TEXT, addr_id "
      "INT)");
  m_->execute(
      "CREATE TABLE mrstestdb.club (id INT PRIMARY KEY, sponsor_id INT)");
  m_->execute("INSERT INTO mrstestdb.addr VALUES (1, 'Helsinki')");
  m_->execute("INSERT INTO mrstestdb.sponsor VALUES (1, 's', 1)");
  m_->execute("INSERT INTO mrstestdb.club VALUES (1, 1)");
  auto root =
      JsonMappingBuilder("mrstestdb", "club", TableFlag::WITH_UPDATE)
          .field("id")
          .field_to_one(
              "sponsor",
              ViewBuilder("sponsor", TableFlag::WITH_UPDATE)
                  .field("id", FieldFlag::DISABLED)
                  .field("name")
                  .field_to_one("address",
                                ViewBuilder("addr", TableFlag::WITH_UPDATE)
                                    .field("id")
                                    .field("city"),
                                false, {{"addr_id", "id"}}),
              false, {{"sponsor_id", "id"}})
          .resolve(m_.get());
  const auto pk = parse_pk(R"*({"id":1})*");
  std::vector<int> ids;
  EXPECT_UPDATE(root, R"*({"id": 1, "sponsor": {"name": "s",
    "address": {"id": 1, "city": "Helsinki"}}})*",
                pk, ids);
  EXPECT_DUALITY_ERROR(test_update(root, R"*({"id": 1, "sponsor": {"name": "s",
    "address": {"id": 1, "city": "Espoo"}}})*",
                                   pk, ids),
                       "does not have the key of table `sponsor`");
}

TEST_F(JsonMappingUpdate, same_json) {
  const auto same = [](const std::string &a, const std::string &b) {
    return mrs::database::dv::same_json(make_json(a), make_json(b));
  };
  EXPECT_TRUE(same(R"*({"a": 1, "b": [1, {"c": null}]})*",
                   R"*({"b": [1, {"c": null}], "a": 1})*"));
  EXPECT_FALSE(same(R"*({"a": 1})*", R"*({"a": 2})*"));
  EXPECT_FALSE(same(R"*({"a": 1})*", R"*({"b": 1})*"));
  EXPECT_FALSE(same(R"*({"a": 1})*", R"*({"a": 1, "b": 1})*"));
  EXPECT_FALSE(same(R"*([1, 2])*", R"*([1])*"));
  EXPECT_FALSE(same(R"*([])*", R"*({})*"));
  EXPECT_FALSE(same(R"*({"a": 1, "a": 1})*", R"*({"a": 1, "b": 2})*"));
  EXPECT_FALSE(same(R"*({"a": 1, "b": 2})*", R"*({"a": 1, "a": 1})*"));
}

TEST_F(JsonMappingUpdate, cycle) {
  prepare(TestSchema::CYCLE);

  auto root =
      JsonMappingBuilder("mrstestdb", "person", TableFlag::WITH_UPDATE)
          .field("id")
          .field("name")
          .field_to_one("parent", ViewBuilder("person", TableFlag::WITH_UPDATE)
                                      .field("id")
                                      .field("name"))
          .field_to_many("children",
                         ViewBuilder("person", TableFlag::WITH_INSERT |
                                                   TableFlag::WITH_UPDATE)
                             .field("id")
                             .field("name"))
          .resolve(m_.get(), true);

  std::vector<int> ids;

  // not referenced by any other rows
  {
    EXPECT_UPDATE(root, R"*({
    "id": 4,
    "name": "GrandChild2",
    "parent": {
        "id": 2,
        "name": "Child1"
    },
    "children": []
})*",
                  parse_pk(R"*({"id":4})*"), ids);
  }
  // referenced by children
  {
    EXPECT_UPDATE(root, R"*({
    "id": 1,
    "name": "Root",
    "parent": {},
    "children": [
      {
        "id": 2,
        "name": "Child"
      }
    ]
})*",
                  parse_pk(R"*({"id":1})*"), ids);
  }
  // referenced by grandchild and references root
  {
    EXPECT_UPDATE(root, R"*({
    "id": 2,
    "name": "Child1",
    "parent": {
        "id": 1,
        "name": "Root"
    },
    "children": [
      {
        "id": 5,
        "name": "New"
      }
    ]
}
)*",
                  parse_pk(R"*({"id":2})*"), ids);
  }
}

TEST_F(JsonMappingUpdate, composite_key) {
  prepare(TestSchema::COMPOSITE);

  auto root =
      JsonMappingBuilder("mrstestdb", "root", TableFlag::WITH_UPDATE)
          .field("id1")
          .field("id2")
          .field("data1")
          .field_to_one("child_11",
                        ViewBuilder("child_11", TableFlag::WITH_UPDATE)
                            .field("id1")
                            .field("id2")
                            .field("data"))
          .field_to_many("child_1n",
                         ViewBuilder("child_1n", TableFlag::WITH_INSERT |
                                                     TableFlag::WITH_UPDATE)
                             .field("id1")
                             .field("id2")
                             .field("data"))
          .field_to_many(
              "child_nm_join",
              ViewBuilder("child_nm_join",
                          TableFlag::WITH_INSERT | TableFlag::WITH_UPDATE)
                  .field("child_id1")
                  .field("child_id2")
                  .field("root_id1")
                  .field("root_id2")
                  .field_to_one("child",
                                ViewBuilder("child_nm", TableFlag::WITH_UPDATE)
                                    .field("id1")
                                    .field("id2")
                                    .field("data")))
          .resolve(m_.get(), true);

  std::vector<int> ids;
  EXPECT_UPDATE(root, R"*({
    "id1": 101,
    "id2": 1001,
    "data1": "new root2",
    "child_11": {
        "id1": 112,
        "id2": 1112,
        "data": "child3"
    },
    "child_1n": [
        {
            "id1": 522,
            "id2": 1200,
            "data": "data3"
        }
    ],
    "child_nm_join": [
        {
            "child": {
                "id1": 201,
                "id2": 2000,
                "data": "nm2"
            },
            "root_id1": 101,
            "root_id2": 1001,
            "child_id1": 201,
            "child_id2": 2000
        }
    ]
})*",
                parse_pk(R"*({"id1":101, "id2":1001})*"), ids);
}

TEST_F(JsonMappingUpdate, column_no_update) {
  prepare(TestSchema::AUTO_INC);

  auto root =
      JsonMappingBuilder("mrstestdb", "root", TableFlag::WITH_UPDATE)
          .field("_id", "id", FieldFlag::AUTO_INC)
          .field("data", "data1", FieldFlag::WITH_NOUPDATE)
          .field_to_one(
              "child11",
              ViewBuilder("child_11", TableFlag::WITH_UPDATE)
                  .field("child11Id", "id", FieldFlag::AUTO_INC)
                  .field("child11Data", "data", FieldFlag::WITH_NOUPDATE)
                  .field_to_one(
                      "child1111",
                      ViewBuilder("child_11_11", TableFlag::WITH_UPDATE)
                          .field("child1111Id", "id", FieldFlag::AUTO_INC)
                          .field("child1111Data", "data",
                                 FieldFlag::WITH_NOUPDATE)))
          .field_to_many(
              "child1n",
              ViewBuilder("child_1n", TableFlag::WITH_UPDATE)
                  .field("chld1nId", "id", FieldFlag::AUTO_INC)
                  .field("child1nData", "data", FieldFlag::WITH_NOUPDATE)
                  .field_to_many(
                      "child1n1n",
                      ViewBuilder("child_1n_1n", TableFlag::WITH_UPDATE)
                          .field("child1n1nId", "id", FieldFlag::AUTO_INC)
                          .field("child1n1nData", "data",
                                 FieldFlag::WITH_NOUPDATE)))
          .field_to_many(
              "childnm",
              ViewBuilder("child_nm_join", 0)
                  .field("nmRootId", "root_id")
                  .field("nmChildId", "child_id")
                  .field_to_one(
                      "child",
                      ViewBuilder("child_nm", TableFlag::WITH_UPDATE)
                          .field("childnmId", "id", FieldFlag::AUTO_INC)
                          .field("data", FieldFlag::WITH_NOUPDATE)))
          .resolve(m_.get());
  SCOPED_TRACE(root->as_graphql());

  std::vector<int> ids;
  const auto doc = R"*({
  "_id": 9,
  "data": "hello",
  "child11": {
    "child1111": {
      "child1111Id": 10,
      "child1111Data": "abc-1"
    },
    "child11Id": 21,
    "child11Data": "ref11-2"
  },
  "child1n": [
    {
      "chld1nId": 4,
      "child1n1n": [
        {
          "child1n1nId": 30,
          "child1n1nData": "1n1n-1"
        },
        {
          "child1n1nId": 31,
          "child1n1nData": "1n1n-2"
        }
      ],
      "child1nData": "ref1n-4"
    },
    {
      "chld1nId": 5,
      "child1n1n": [],
      "child1nData": "ref1n-5"
    },
    {
      "chld1nId": 6,
      "child1n1n": [
        {
          "child1n1nId": 32,
          "child1n1nData": "1n1n-3"
        }
      ],
      "child1nData": "ref1n-6"
    }
  ],
  "childnm": [
    {
      "child": {
        "data": "DATA2",
        "childnmId": 2
      },
      "nmRootId": 9,
      "nmChildId": 2
    },
    {
      "child": {
        "data": "DATA3",
        "childnmId": 3
      },
      "nmRootId": 9,
      "nmChildId": 3
    }
  ]
}
)*";

  // no changes should succeed
  EXPECT_UPDATE(root, doc, parse_pk(R"*({"id":9})*"), ids);

  // changes on NOUPDATE columns should fail
  const auto paths = {
      "/data",
      "/child11/child11Data",
      "/child11/child1111/child1111Data",
      "/child1n/0/child1nData",
      "/child1n/0/child1n1n/0/child1n1nData",
      "/childnm/0/child/data",
      "/childnm/1/child/data",
  };

  for (const auto path : paths) {
    SCOPED_TRACE(path);
    auto test_doc = make_json(doc);

    rapidjson::Pointer(path).Set(test_doc, "CHANGED DATA");

    EXPECT_DUALITY_ERROR(test_update(root, pprint_json(test_doc),
                                     parse_pk(R"*({"id":9})*"), ids),
                         "does not allow UPDATE for field");
  }
}
