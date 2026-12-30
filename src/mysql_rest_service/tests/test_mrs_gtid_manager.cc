/*  Copyright (c) 2022, 2026, Oracle and/or its affiliates.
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

#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <string>
#include <vector>

#include "mrs/gtid_manager.h"

using Gtid = mrs::database::Gtid;
using GtidSet = mrs::database::GtidSet;

const auto k_ok = mrs::GtidAction::k_is_on_server;
const auto k_none = mrs::GtidAction::k_not_found;
const auto k_update = mrs::GtidAction::k_needs_update;

class GtidManagerTest : public testing::Test {
 public:
  static mysql_harness::TcpDestination make_addr(uint8_t id, uint16_t port) {
    using namespace std::string_literals;
    return {"127.0.0."s + std::to_string(id), port};
  }

  // a server's position, as @@gtid_current_pos lists it
  static std::vector<GtidSet> position(std::vector<std::string> gtids) {
    return {gtids.begin(), gtids.end()};
  }

  void SetUp() override {
    sut_.configure("{\"gtid\":{\"cache\":{\"enable\":true}}}");
  }

  const mysql_harness::TcpDestination k_addr1{make_addr(1, 1000)};
  const mysql_harness::TcpDestination k_addr2{make_addr(2, 1000)};
  const mysql_harness::TcpDestination k_addr3{make_addr(2, 1001)};
  mrs::GtidManager sut_{};
};

TEST_F(GtidManagerTest, not_cached) {
  for (const auto &addr : {k_addr1, k_addr2, k_addr3})
    sut_.reinitialize(addr, {});

  for (int i = 0; i < 2; ++i) {
    for (const auto &addr : {k_addr1, k_addr2, k_addr3}) {
      for (const char *gtid : {"0-1-1", "1-1-2", "0-1-3"})
        ASSERT_EQ(k_none, sut_.is_executed_on_server(addr, Gtid{gtid}));
    }
  }
}

TEST_F(GtidManagerTest, remembered_on_one_server_only) {
  sut_.reinitialize(k_addr1, {});
  sut_.reinitialize(k_addr2, {});

  sut_.remember(k_addr1, Gtid{"0-1-5"});
  sut_.remember(k_addr1, Gtid{"1-1-2"});

  ASSERT_EQ(k_ok, sut_.is_executed_on_server(k_addr1, Gtid{"0-1-5"}));
  // what came before it in the domain is there too
  ASSERT_EQ(k_ok, sut_.is_executed_on_server(k_addr1, Gtid{"0-1-4"}));
  ASSERT_EQ(k_ok, sut_.is_executed_on_server(k_addr1, Gtid{"1-1-2"}));
  ASSERT_EQ(k_none, sut_.is_executed_on_server(k_addr1, Gtid{"0-1-6"}));
  ASSERT_EQ(k_none, sut_.is_executed_on_server(k_addr1, Gtid{"2-1-1"}));

  ASSERT_EQ(k_none, sut_.is_executed_on_server(k_addr2, Gtid{"0-1-5"}));
  ASSERT_EQ(k_none, sut_.is_executed_on_server(k_addr2, Gtid{"1-1-2"}));
}

TEST_F(GtidManagerTest, remembered_on_two_servers) {
  sut_.reinitialize(k_addr1, {});
  sut_.reinitialize(k_addr2, {});
  sut_.reinitialize(k_addr3, {});

  sut_.remember(k_addr1, Gtid{"0-1-5"});
  sut_.remember(k_addr2, Gtid{"0-1-3"});

  ASSERT_EQ(k_ok, sut_.is_executed_on_server(k_addr1, Gtid{"0-1-5"}));
  ASSERT_EQ(k_ok, sut_.is_executed_on_server(k_addr2, Gtid{"0-1-3"}));
  ASSERT_EQ(k_none, sut_.is_executed_on_server(k_addr2, Gtid{"0-1-5"}));
  ASSERT_EQ(k_none, sut_.is_executed_on_server(k_addr3, Gtid{"0-1-3"}));
}

// an older GTID arriving later (another connection's answer) takes nothing
// back
TEST_F(GtidManagerTest, remembering_an_older_gtid_keeps_the_newer_one) {
  sut_.reinitialize(k_addr1, {});
  sut_.remember(k_addr1, Gtid{"0-1-9"});
  sut_.remember(k_addr1, Gtid{"0-1-4"});
  ASSERT_EQ(k_ok, sut_.is_executed_on_server(k_addr1, Gtid{"0-1-9"}));
}

// after a promotion: the new primary's GTIDs go on in the same domain
TEST_F(GtidManagerTest, gtids_of_another_server_in_the_domain) {
  sut_.reinitialize(k_addr1, position({"0-1-7"}));
  sut_.remember(k_addr1, Gtid{"0-2-8"});
  ASSERT_EQ(k_ok, sut_.is_executed_on_server(k_addr1, Gtid{"0-1-7"}));
  ASSERT_EQ(k_ok, sut_.is_executed_on_server(k_addr1, Gtid{"0-2-8"}));
  ASSERT_EQ(k_none, sut_.is_executed_on_server(k_addr1, Gtid{"0-2-9"}));
}

TEST_F(GtidManagerTest, an_invalid_gtid_is_nowhere) {
  sut_.reinitialize(k_addr1, position({"0-1-7"}));
  sut_.remember(k_addr1, Gtid{"junk"});
  ASSERT_EQ(k_none, sut_.is_executed_on_server(k_addr1, Gtid{"junk"}));
  ASSERT_EQ(k_none, sut_.is_executed_on_server(k_addr1, Gtid{""}));
  ASSERT_EQ(k_ok, sut_.is_executed_on_server(k_addr1, Gtid{"0-1-7"}));
}

TEST_F(GtidManagerTest, missing_initialization_is_notified_to_user) {
  // the first call for a server says that its position has to be read
  ASSERT_EQ(k_update, sut_.is_executed_on_server(k_addr1, Gtid{"0-1-1"}));
  ASSERT_EQ(k_none, sut_.is_executed_on_server(k_addr1, Gtid{"0-1-1"}));
  ASSERT_EQ(k_none, sut_.is_executed_on_server(k_addr1, Gtid{"1-1-2"}));

  ASSERT_EQ(k_update, sut_.is_executed_on_server(k_addr2, Gtid{"0-1-1"}));
  ASSERT_EQ(k_none, sut_.is_executed_on_server(k_addr2, Gtid{"0-1-1"}));

  sut_.reinitialize(k_addr1, position({"0-1-100", "1-1-300"}));
  sut_.reinitialize(k_addr2, {});

  ASSERT_EQ(k_ok, sut_.is_executed_on_server(k_addr1, Gtid{"0-1-1"}));
  ASSERT_EQ(k_ok, sut_.is_executed_on_server(k_addr1, Gtid{"1-1-2"}));
  ASSERT_EQ(k_ok, sut_.is_executed_on_server(k_addr1, Gtid{"1-1-200"}));
  ASSERT_EQ(k_none, sut_.is_executed_on_server(k_addr2, Gtid{"1-1-2"}));
}

TEST_F(GtidManagerTest, reinitialize) {
  sut_.reinitialize(k_addr1, position({"0-1-100", "1-1-300"}));
  sut_.reinitialize(k_addr2, {});

  ASSERT_EQ(k_ok, sut_.is_executed_on_server(k_addr1, Gtid{"0-1-1"}));
  ASSERT_EQ(k_ok, sut_.is_executed_on_server(k_addr1, Gtid{"1-1-200"}));
  ASSERT_EQ(k_none, sut_.is_executed_on_server(k_addr2, Gtid{"0-1-1"}));

  ASSERT_EQ(k_none, sut_.is_executed_on_server(k_addr1, Gtid{"0-1-200"}));
  ASSERT_EQ(k_none, sut_.is_executed_on_server(k_addr1, Gtid{"1-1-400"}));
}

// a server set up anew is behind what was known of it
TEST_F(GtidManagerTest, reinitialize_takes_the_position_back) {
  sut_.reinitialize(k_addr1, position({"0-1-100"}));
  sut_.reinitialize(k_addr1, position({"0-1-40"}));
  ASSERT_EQ(k_none, sut_.is_executed_on_server(k_addr1, Gtid{"0-1-100"}));
  ASSERT_EQ(k_ok, sut_.is_executed_on_server(k_addr1, Gtid{"0-1-40"}));
}

TEST_F(GtidManagerTest, reinitialize_and_update) {
  sut_.reinitialize(k_addr1, position({"0-1-100"}));

  ASSERT_EQ(k_ok, sut_.is_executed_on_server(k_addr1, Gtid{"0-1-2"}));
  ASSERT_EQ(k_none, sut_.is_executed_on_server(k_addr1, Gtid{"0-1-200"}));

  sut_.remember(k_addr1, Gtid{"0-1-200"});
  ASSERT_EQ(k_ok, sut_.is_executed_on_server(k_addr1, Gtid{"0-1-200"}));
}
