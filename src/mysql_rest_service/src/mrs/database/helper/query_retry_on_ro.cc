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

#include "mrs/database/helper/query_retry_on_ro.h"

#include "mrs/database/helper/query_gtid_executed.h"

#include "mysql/harness/logging/logging.h"

IMPORT_LOG_FUNCTIONS()

namespace mrs {
namespace database {

using MySQLSession = mysqlrouter::MySQLSession;
using sqlstring = mysqlrouter::sqlstring;
using ConnectionParameters =
    collector::CountedMySQLSession::ConnectionParameters;

static bool is_rw(collector::MySQLConnection connection) {
  return connection == collector::kMySQLConnectionMetadataRW ||
         connection == collector::kMySQLConnectionUserdataRW;
}

QueryRetryOnRO::QueryRetryOnRO(collector::MysqlCacheManager *cache,
                               CachedSession &session,
                               GtidManager *gtid_manager,
                               FilterObjectGenerator &fog,
                               uint64_t wait_gtid_timeout, bool fixed_session)
    : session_{session},
      gtid_manager_{gtid_manager},
      cache_{cache},
      fog_{fog},
      filter_object_has_asof_{fog_.has_asof()},
      wait_gtid_timeout_{wait_gtid_timeout},
      fixed_session_{fixed_session} {
  if (filter_object_has_asof_) {
    gtid_ = fog_.get_asof();
  }
}

void QueryRetryOnRO::wait_for_own_write(const std::string &gtid) {
  if (filter_object_has_asof_ || gtid.empty() || cache_->reads_in_sync())
    return;
  own_write_ = true;
  gtid_ = Gtid{gtid};
}

void QueryRetryOnRO::before_query() {
  if (!filter_object_has_asof_ && !own_write_) return;

  const bool is_session_rw =
      fixed_session_ || is_rw(cache_->get_type(session_));
  if (own_write_) {
    // the server of the writes has what the session wrote
    if (is_session_rw) return;
  } else if (is_session_rw) {
    using_rw_connection();
  } else {
    using_ro_connection();
  }

  if (has_gtid(session_.get(), gtid_manager_, gtid_)) return;

  if (wait_gtid_executed(session_.get(), gtid_, wait_gtid_timeout_)) {
    // the server the wait ran on (see has_gtid())
    gtid_manager_->remember(
        session_->get_connection_parameters().conn_opts.destination, gtid_);
    return;
  }

  // the reader hasn't got it in time: the writer has, if anyone
  if (is_session_rw) throw_timeout();
  if (own_write_) {
    // no server takes the writes now (a failover): the read stays where it
    // is, the wait fails no request
    try {
      session_ =
          cache_->get_instance(collector::kMySQLConnectionUserdataRW, false);
    } catch (const std::exception &e) {
      log_debug("own write: no connection for writes (%s), the read stays",
                e.what());
    }
    return;
  }
  session_ = cache_->get_instance(collector::kMySQLConnectionUserdataRW, false);
  switch_ro_to_rw();
  before_query();
}

mysqlrouter::MySQLSession *QueryRetryOnRO::get_session() {
  return session_.get();
}

const FilterObjectGenerator &QueryRetryOnRO::get_fog() { return fog_; }

}  // namespace database
}  // namespace mrs
