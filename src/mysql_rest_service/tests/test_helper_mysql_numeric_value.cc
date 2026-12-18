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

#include "helper/mysql_numeric_value.h"

using helper::get_type_inside_text;
using helper::kDataFloat;
using helper::kDataInteger;
using helper::kDataString;

TEST(GetTypeInsideText, integers) {
  EXPECT_EQ(kDataInteger, get_type_inside_text("0"));
  EXPECT_EQ(kDataInteger, get_type_inside_text("123"));
  EXPECT_EQ(kDataInteger, get_type_inside_text("-5"));
  EXPECT_EQ(kDataInteger, get_type_inside_text("+5"));
}

TEST(GetTypeInsideText, floats_with_exponent) {
  EXPECT_EQ(kDataFloat, get_type_inside_text("1e+5"));
  EXPECT_EQ(kDataFloat, get_type_inside_text("-2E-3"));
  EXPECT_EQ(kDataFloat, get_type_inside_text("1e5"));
}

TEST(GetTypeInsideText, decimals) {
  EXPECT_EQ(kDataFloat, get_type_inside_text("1.5"));
  EXPECT_EQ(kDataFloat, get_type_inside_text("-0.25"));
  EXPECT_EQ(kDataFloat, get_type_inside_text("1.5E-3"));
}

// A value that is not called a number is written into SQL as a string.
TEST(GetTypeInsideText, strings) {
  EXPECT_EQ(kDataString, get_type_inside_text(""));
  EXPECT_EQ(kDataString, get_type_inside_text("abc"));
  EXPECT_EQ(kDataString, get_type_inside_text("1 OR 1=1"));
  EXPECT_EQ(kDataString, get_type_inside_text("1e"));
  EXPECT_EQ(kDataString, get_type_inside_text("1e+"));
  EXPECT_EQ(kDataString, get_type_inside_text("1."));
  EXPECT_EQ(kDataString, get_type_inside_text(".5"));
  EXPECT_EQ(kDataString, get_type_inside_text("1.5.5"));
  EXPECT_EQ(kDataString, get_type_inside_text("1e5x"));
  EXPECT_EQ(kDataString, get_type_inside_text(" 1"));
  EXPECT_EQ(kDataString, get_type_inside_text("0x1F"));
  EXPECT_EQ(kDataString, get_type_inside_text("+"));
  EXPECT_EQ(kDataString, get_type_inside_text("-"));
  // no digit before the exponent: an identifier to MariaDB
  EXPECT_EQ(kDataString, get_type_inside_text("e+5"));
  EXPECT_EQ(kDataString, get_type_inside_text("+E-1"));
}
