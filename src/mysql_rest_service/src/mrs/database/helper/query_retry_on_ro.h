/* Copyright (c) 2023, 2026, Oracle and/or its affiliates.
   Copyright (c) 2026, 2027, MariaDB plc.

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
   GNU General Public License, version 2.0, for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA */

#ifndef ROUTER_SRC_MYSQL_REST_SERVICE_SRC_MRS_DATABASE_HELPER_QUERY_RETRY_ON_RO_H_
#define ROUTER_SRC_MYSQL_REST_SERVICE_SRC_MRS_DATABASE_HELPER_QUERY_RETRY_ON_RO_H_

#include "collector/mysql_cache_manager.h"
#include "mrs/database/filter_object_generator.h"
#include "mrs/gtid_manager.h"
#include "mrs/interface/query_retry.h"

#include "mysqlrouter/mysql_session.h"

namespace mrs {
namespace database {

class QueryRetryOnRO : public mrs::interface::QueryRetry {
 public:
  using MysqlCacheManager = collector::MysqlCacheManager;
  using CachedSession = MysqlCacheManager::CachedObject;

 public:
  QueryRetryOnRO(collector::MysqlCacheManager *cache, CachedSession &session,
                 GtidManager *gtid_manager, FilterObjectGenerator &fog,
                 uint64_t wait_gtid_timeout, bool fixed_session = false);

  // restd: the session wrote `gtid` a moment ago: the query waits on its
  // server for it and moves to the server of the writes if it doesn't get
  // there in time. Unlike a client's `$asof` this never fails the request,
  // and a `$asof` of the client goes first. Nothing to wait for where
  // every read waits for the cluster (failover_sync_reads).
  void wait_for_own_write(const std::string &gtid);

  void before_query() override;
  mysqlrouter::MySQLSession *get_session() override;
  const FilterObjectGenerator &get_fog() override;

 protected:
  virtual void throw_timeout() const = 0;
  virtual void using_ro_connection() const = 0;
  virtual void using_rw_connection() const = 0;
  virtual void switch_ro_to_rw() const = 0;

 private:
  CachedSession &session_;
  GtidManager *gtid_manager_;
  collector::MysqlCacheManager *cache_;
  FilterObjectGenerator &fog_;
  bool filter_object_has_asof_{false};
  bool own_write_{false};
  Gtid gtid_;
  uint64_t wait_gtid_timeout_;
  // restd: a session that is not the cache's, a signed-in user's own of
  // `passthroughDbUser`: it is on the server the writes go to, and the query
  // must not move to a session of the daemon's account
  bool fixed_session_;
};

}  // namespace database
}  // namespace mrs

#endif  // ROUTER_SRC_MYSQL_REST_SERVICE_SRC_MRS_DATABASE_HELPER_QUERY_RETRY_ON_RO_H_
