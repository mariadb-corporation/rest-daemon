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
  Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301 USA
*/

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <chrono>
#include <map>
#include <mutex>
#include <optional>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <memory>
#include <string>

#include "mrs/endpoint/db_schema_endpoint.h"

#include "mock/mock_endpoint_configuration.h"
#include "mock/mock_handler_factory.h"
#include "mock/mock_rest_handler.h"

using mrs::database::entry::DbSchema;
using mrs::database::entry::EnabledType;
using testing::_;
using testing::NiceMock;

namespace {

// How many handlers of each generation are registered: one generation is
// what a single update of the endpoint creates.
struct Registered {
  int generation{0};
  int of_generation[8]{};
  // the fewest handlers that were registered when one was removed, counted
  // without the removed one
  int fewest_left{1000};

  int all() const {
    int n = 0;
    for (auto count : of_generation) n += count;
    return n;
  }
};

class CountedHandler : public NiceMock<MockRestHandler> {
 public:
  explicit CountedHandler(Registered *registered)
      : registered_{registered}, generation_{registered->generation} {
    ++registered_->of_generation[generation_];
  }
  ~CountedHandler() override {
    --registered_->of_generation[generation_];
    registered_->fewest_left =
        std::min(registered_->fewest_left, registered_->all());
  }

  // what MockRestHandler leaves out
  void initialize(const Configuration &) override {}
  const std::string &get_protocol() const override { return empty_; }
  const std::string &get_service_path() const override { return empty_; }
  const std::string &get_schema_path() const override { return empty_; }
  const std::string &get_db_object_path() const override { return empty_; }

 private:
  Registered *registered_;
  int generation_;
  std::string empty_;
};

// A schema that is public whatever its parents are: the test has none.
class PublicSchemaEndpoint : public mrs::endpoint::DbSchemaEndpoint {
 public:
  using DbSchemaEndpoint::DbSchemaEndpoint;

  EnabledType get_enabled_level() const override {
    return EnabledType::EnabledType_public;
  }
  Uri get_url() const override { return Uri{"/svc/db"}; }
  std::string get_url_path() const override { return "/svc/db"; }
};

class EndpointHandlerReplacementTest : public testing::Test {
 public:
  void SetUp() override {
    const auto create = [this](auto) {
      return std::make_shared<CountedHandler>(&registered_);
    };
    ON_CALL(*factory_, create_db_schema_metadata_catalog_handler(_))
        .WillByDefault(create);
    ON_CALL(*factory_, create_db_schema_metadata_handler(_))
        .WillByDefault(create);
    ON_CALL(*factory_, create_db_schema_openapi_handler(_))
        .WillByDefault(create);
  }

  static DbSchema schema() {
    DbSchema entry;
    entry.id = mrs::UniversalId{{1}};
    entry.name = "db";
    entry.request_path = "/db";
    entry.enabled = EnabledType::EnabledType_public;
    return entry;
  }

  Registered registered_;
  std::shared_ptr<NiceMock<MockHandlerFactory>> factory_{
      std::make_shared<NiceMock<MockHandlerFactory>>()};
  std::shared_ptr<NiceMock<MockEndpointConfiguration>> configuration_{
      std::make_shared<NiceMock<MockEndpointConfiguration>>()};
};

// The metadata monitor sets every entry again when it starts over after a
// refresh that failed. A request must find a handler all the while.
TEST_F(EndpointHandlerReplacementTest,
       the_handlers_stay_until_their_successors_are_registered) {
  auto endpoint = std::make_shared<PublicSchemaEndpoint>(
      schema(), configuration_, factory_);

  endpoint->set(schema(), {});
  ASSERT_EQ(3, registered_.of_generation[0]);

  registered_.generation = 1;
  registered_.fewest_left = 1000;
  endpoint->set(schema(), {});

  EXPECT_EQ(0, registered_.of_generation[0]);
  EXPECT_EQ(3, registered_.of_generation[1]);
  // every handler of the first generation went while all three of the
  // second were there
  EXPECT_GE(registered_.fewest_left, 3);
}

TEST_F(EndpointHandlerReplacementTest, a_disabled_endpoint_has_no_handlers) {
  class Switchable : public PublicSchemaEndpoint {
   public:
    using PublicSchemaEndpoint::PublicSchemaEndpoint;
    EnabledType get_enabled_level() const override { return level; }
    EnabledType level{EnabledType::EnabledType_public};
  };
  auto endpoint =
      std::make_shared<Switchable>(schema(), configuration_, factory_);

  endpoint->set(schema(), {});
  ASSERT_EQ(3, registered_.all());

  endpoint->level = EnabledType::EnabledType_none;
  endpoint->set(schema(), {});
  EXPECT_EQ(0, registered_.all());
}

}  // namespace
