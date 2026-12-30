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

#include "mrs/database/helper/gtid.h"

using Gtid = mrs::database::Gtid;
using GtidSet = mrs::database::GtidSet;
using GtidSets = mrs::database::GtidSets;
using mrs::database::contains;
using mrs::database::is_ahead;
using mrs::database::to_position;

TEST(Gtid, parses_domain_server_sequence) {
  Gtid gtid{"3-12-4500"};
  ASSERT_TRUE(gtid.valid());
  EXPECT_EQ(3u, gtid.get_uid());
  EXPECT_EQ(12u, gtid.server());
  EXPECT_EQ(4500u, gtid.sequence());
  EXPECT_EQ("3-12-4500", gtid.to_string());
}

TEST(Gtid, takes_the_largest_values) {
  Gtid gtid{"4294967295-4294967295-18446744073709551615"};
  ASSERT_TRUE(gtid.valid());
  EXPECT_EQ(4294967295u, gtid.get_uid());
  EXPECT_EQ(18446744073709551615ull, gtid.sequence());
}

TEST(Gtid, refuses_anything_else) {
  for (const char *text :
       {"", "0", "0-1", "0-1-", "-1-2", "0--2", "0-1-2-3", "0-1-2,0-1-3",
        "a-1-2", "0-1-2x", " 0-1-2", "0-1-2 ", "0-1--2", "+0-1-2",
        "4294967296-1-2", "0-1-18446744073709551616",
        // a MySQL GTID
        "3e11fa47-71ca-11e1-9e33-c80aa9429562:23"}) {
    Gtid gtid;
    EXPECT_FALSE(gtid.parse(text)) << text;
    EXPECT_FALSE(gtid.valid()) << text;
    EXPECT_EQ("", gtid.to_string()) << text;
  }
}

TEST(Gtid, a_failed_parse_leaves_nothing_of_the_value_before) {
  Gtid gtid{"0-1-2"};
  EXPECT_FALSE(gtid.parse("junk"));
  EXPECT_FALSE(gtid.valid());
  EXPECT_EQ(Gtid{}, gtid);
}

TEST(GtidSet, contains_everything_up_to_its_gtid) {
  GtidSet set{"0-1-100"};
  EXPECT_TRUE(set.contains(Gtid{"0-1-1"}));
  EXPECT_TRUE(set.contains(Gtid{"0-1-100"}));
  EXPECT_FALSE(set.contains(Gtid{"0-1-101"}));
}

// after a promotion the next transactions carry the new primary's id
TEST(GtidSet, the_server_does_not_matter) {
  GtidSet set{"0-2-100"};
  EXPECT_TRUE(set.contains(Gtid{"0-1-99"}));
  EXPECT_FALSE(set.contains(Gtid{"0-1-101"}));
}

TEST(GtidSet, contains_nothing_of_another_domain) {
  GtidSet set{"0-1-100"};
  EXPECT_FALSE(set.contains(Gtid{"1-1-1"}));
}

TEST(GtidSet, an_empty_set_or_an_invalid_gtid) {
  EXPECT_FALSE(GtidSet{}.contains(Gtid{"0-1-1"}));
  EXPECT_FALSE(GtidSet{"0-1-100"}.contains(Gtid{}));
}

TEST(GtidSet, a_position_has_what_one_of_its_domains_has) {
  const GtidSets position{GtidSet{"0-1-100"}, GtidSet{"1-5-7"}};
  EXPECT_TRUE(contains(position, Gtid{"1-9-7"}));
  EXPECT_FALSE(contains(position, Gtid{"1-5-8"}));
  EXPECT_FALSE(contains(position, Gtid{"2-1-1"}));
  EXPECT_FALSE(contains(GtidSets{}, Gtid{"0-1-1"}));
}

TEST(GtidSet, merging_moves_it_forward_only) {
  GtidSet set{"0-1-100"};
  EXPECT_TRUE(set.merge(Gtid{"0-1-50"}));
  EXPECT_EQ("0-1-100", set.to_string());
  EXPECT_TRUE(set.merge(Gtid{"0-2-150"}));
  EXPECT_EQ("0-2-150", set.to_string());
}

TEST(GtidSet, does_not_merge_another_domain_or_an_invalid_gtid) {
  GtidSet set{"0-1-100"};
  EXPECT_FALSE(set.merge(Gtid{"1-1-500"}));
  EXPECT_FALSE(set.merge(Gtid{}));
  EXPECT_EQ("0-1-100", set.to_string());
}

TEST(GtidSet, an_empty_set_takes_the_first_gtid) {
  GtidSet set;
  EXPECT_TRUE(set.merge(Gtid{"7-1-5"}));
  EXPECT_EQ(7u, set.get_uid());
  EXPECT_TRUE(set.contains(Gtid{"7-1-5"}));
}

TEST(GtidSet, a_position_from_the_servers_text) {
  const auto position = to_position("0-1-100,1-5-7");
  ASSERT_EQ(2u, position.size());
  EXPECT_EQ("0-1-100", position[0].to_string());
  EXPECT_EQ("1-5-7", position[1].to_string());
  EXPECT_TRUE(to_position("").empty());
  EXPECT_EQ(1u, to_position("0-1-100,nonsense").size());
}

TEST(GtidSet, a_position_is_ahead_by_a_transaction_the_other_lacks) {
  EXPECT_TRUE(is_ahead(to_position("0-2-8"), to_position("0-1-7")));
  EXPECT_FALSE(is_ahead(to_position("0-1-7"), to_position("0-2-8")));
  EXPECT_FALSE(is_ahead(to_position("0-1-7"), to_position("0-1-7")));
  // a domain the other doesn't have
  EXPECT_TRUE(is_ahead(to_position("0-1-7,1-1-1"), to_position("0-1-9")));
  EXPECT_FALSE(is_ahead(to_position(""), to_position("0-1-9")));
  EXPECT_TRUE(is_ahead(to_position("0-1-9"), to_position("")));
}
