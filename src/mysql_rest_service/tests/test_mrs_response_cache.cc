/*
  Copyright (c) 2027, MariaDB plc.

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

#include <gtest/gtest.h>

#include <chrono>
#include <string>
#include <thread>

#include "http/base/uri.h"
#include "mrs/rest/response_cache.h"

// restd: the endpoint response cache, where it differs from upstream's.

namespace {

using Uri = http::base::Uri;

const char kSmallCache[] = R"({"responseCache":{"maxCacheSize":250}})";
const std::string kAnswer(100, 'a');

}  // namespace

TEST(ResponseCache, the_default_size_is_the_one_given) {
  mrs::ResponseCache files{"fileCache"};
  mrs::ResponseCache responses{"responseCache",
                               mrs::k_default_response_cache_size};
  EXPECT_EQ(files.max_cache_size(), mrs::k_default_object_cache_size);
  EXPECT_EQ(responses.max_cache_size(), mrs::k_default_response_cache_size);

  responses.configure(kSmallCache);
  EXPECT_EQ(responses.max_cache_size(), 250u);
  responses.configure("{}");
  EXPECT_EQ(responses.max_cache_size(), mrs::k_default_response_cache_size);
}

TEST(ResponseCache, the_variant_of_the_answer_is_part_of_the_key) {
  mrs::ResponseCache cache{"responseCache"};
  mrs::ItemEndpointResponseCache endpoint{&cache, 60000};
  const Uri uri{"/svc/app/t?offset=1"};

  ASSERT_TRUE(endpoint.create_table_entry(uri, "", false, "numbers", 1));
  EXPECT_FALSE(endpoint.lookup_table(uri, "", true));
  ASSERT_TRUE(endpoint.create_table_entry(uri, "", true, "strings", 1));

  EXPECT_EQ(endpoint.lookup_table(uri, "", false)->data, "numbers");
  EXPECT_EQ(endpoint.lookup_table(uri, "", true)->data, "strings");
  // and the owner of the rows, as before
  EXPECT_FALSE(endpoint.lookup_table(uri, "someone", false));
}

TEST(ResponseCache, a_newer_answer_replaces_the_entry) {
  mrs::ResponseCache cache{"responseCache"};
  cache.configure(kSmallCache);
  mrs::ItemEndpointResponseCache endpoint{&cache, 60000};
  const Uri uri{"/svc/app/t"};

  ASSERT_TRUE(endpoint.create_table_entry(uri, "", false, kAnswer, 1));
  const std::string newer(100, 'b');
  ASSERT_TRUE(endpoint.create_table_entry(uri, "", false, newer, 1));
  EXPECT_EQ(endpoint.lookup_table(uri, "", false)->data, newer);

  // the entry that was replaced takes no room: a second answer fits, and
  // the third pushes out the oldest, which is the newer one of the first key
  const Uri second{"/svc/app/t/2"}, third{"/svc/app/t/3"};
  ASSERT_TRUE(endpoint.create_table_entry(second, "", false, kAnswer, 1));
  EXPECT_TRUE(endpoint.lookup_table(uri, "", false));
  ASSERT_TRUE(endpoint.create_table_entry(third, "", false, kAnswer, 1));
  EXPECT_FALSE(endpoint.lookup_table(uri, "", false));
  EXPECT_TRUE(endpoint.lookup_table(second, "", false));
  EXPECT_TRUE(endpoint.lookup_table(third, "", false));
}

TEST(ResponseCache, an_expired_entry_leaves_once) {
  mrs::ResponseCache cache{"responseCache"};
  cache.configure(kSmallCache);
  mrs::ItemEndpointResponseCache endpoint{&cache, 1};
  const Uri uri{"/svc/app/t"};

  // two requests find the entry expired: both hold it, both remove it
  auto entry = endpoint.create_table_entry(uri, "", false, kAnswer, 1);
  ASSERT_TRUE(entry);
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  cache.remove(entry);
  cache.remove(entry);
  EXPECT_FALSE(endpoint.lookup_table(uri, "", false));

  // the cache's size is right: two answers of 100 bytes fit in 250
  mrs::ItemEndpointResponseCache lasting{&cache, 60000};
  const Uri second{"/svc/app/t/2"}, third{"/svc/app/t/3"};
  ASSERT_TRUE(lasting.create_table_entry(second, "", false, kAnswer, 1));
  ASSERT_TRUE(lasting.create_table_entry(third, "", false, kAnswer, 1));
  EXPECT_TRUE(lasting.lookup_table(second, "", false));
  EXPECT_TRUE(lasting.lookup_table(third, "", false));
}

TEST(ResponseCache, a_peek_finds_what_has_not_expired) {
  mrs::ResponseCache cache{"responseCache"};
  mrs::ItemEndpointResponseCache lasting{&cache, 60000};
  mrs::ItemEndpointResponseCache brief{&cache, 1};
  const Uri uri{"/svc/app/t"};

  EXPECT_FALSE(lasting.peek_table(uri, "", false));
  ASSERT_TRUE(lasting.create_table_entry(uri, "", false, kAnswer, 1));
  ASSERT_TRUE(brief.create_table_entry(uri, "", false, kAnswer, 1));
  std::this_thread::sleep_for(std::chrono::milliseconds(20));

  EXPECT_TRUE(lasting.peek_table(uri, "", false));
  EXPECT_FALSE(lasting.peek_table(uri, "", true));
  EXPECT_FALSE(brief.peek_table(uri, "", false));
}
