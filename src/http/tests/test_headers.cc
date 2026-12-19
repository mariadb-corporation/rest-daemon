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

#include <gtest/gtest.h>

#include <string>
#include <string_view>

#include "http/base/headers.h"

using namespace std::string_literals;
using namespace std::string_view_literals;
using http::base::compare_case_insensitive;

TEST(HttpHeaders, CompareCaseInsensitive) {
  EXPECT_TRUE(compare_case_insensitive("Content-Length", "content-length"sv));
  EXPECT_TRUE(compare_case_insensitive("KEEP-ALIVE", "Keep-Alive"sv));
  EXPECT_TRUE(compare_case_insensitive("", ""sv));
  EXPECT_FALSE(compare_case_insensitive("close", "closed"sv));
  EXPECT_FALSE(compare_case_insensitive("closed", "close"sv));
  EXPECT_FALSE(compare_case_insensitive("Host", "Hosu"sv));
}

// Every byte counts, also after a NUL.
TEST(HttpHeaders, CompareCaseInsensitiveAfterNul) {
  EXPECT_FALSE(compare_case_insensitive("a\0b"s, "a\0c"sv));
  EXPECT_TRUE(compare_case_insensitive("a\0B"s, "A\0b"sv));
}

// Reads no further than the view's size: the view's text continues past it.
TEST(HttpHeaders, CompareCaseInsensitiveWithoutNul) {
  const std::string text{"Connection: close"};
  EXPECT_TRUE(compare_case_insensitive("connection",
                                       std::string_view{text.data(), 10}));
}

// Bytes outside ASCII are compared as they are.
TEST(HttpHeaders, CompareCaseInsensitiveNonAscii) {
  EXPECT_TRUE(compare_case_insensitive("\xC4", "\xC4"sv));
  EXPECT_FALSE(compare_case_insensitive("\xC4", "\xE4"sv));
}

TEST(HttpHeaders, FindIgnoresCase) {
  http::base::Headers headers;
  headers.add("Content-Type", "text/html");
  ASSERT_NE(nullptr, headers.find("content-type"));
  EXPECT_EQ("text/html", *headers.find("CONTENT-TYPE"));
  EXPECT_EQ(nullptr, headers.find("content-typ"));
  EXPECT_EQ(nullptr, headers.find("Content-Type\0x"sv));
}

int main(int argc, char *argv[]) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
