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

#include "collector/failover_selector.h"

#include <cstdlib>
#include <cstring>
#ifndef _WIN32
#include <strings.h>
#endif

#include "mysql/harness/string_utils.h"
#include "mysqld_error.h"
#include "mysqlrouter/mysql_session.h"

namespace collector {

namespace {

using mysqlrouter::MySQLSession;

// One statement for all a poll needs. A node outside the primary component
// answers it too, also with wsrep_reject_queries set (M6.0).
const char kStatusQuery[] =
    "SELECT VARIABLE_NAME, VARIABLE_VALUE"
    " FROM information_schema.GLOBAL_STATUS WHERE VARIABLE_NAME IN"
    " ('wsrep_cluster_status', 'wsrep_ready', 'wsrep_local_state',"
    " 'wsrep_cluster_state_uuid', 'wsrep_gcomm_uuid',"
    " 'wsrep_incoming_addresses')"
    " UNION ALL SELECT 'read_only', @@GLOBAL.read_only"
    " UNION ALL SELECT 'wsrep_reject_queries', @@GLOBAL.wsrep_reject_queries";

#ifdef _WIN32
#define strcasecmp _stricmp
#endif

bool is_on(const char *value) {
  return strcmp(value, "ON") == 0 || strcmp(value, "1") == 0;
}

// read_only has more values than ON on newer servers (NO_LOCK,
// NO_LOCK_NO_ADMIN): all but OFF refuse writes
bool is_off(const char *value) {
  return strcmp(value, "OFF") == 0 || strcmp(value, "0") == 0;
}

void set(GaleraNodeStatus *status, const char *name, const char *value) {
  // the names are upper case in GLOBAL_STATUS
  if (strcasecmp(name, "wsrep_cluster_status") == 0) {
    status->is_galera = true;
    status->cluster_status = value;
  } else if (strcasecmp(name, "wsrep_ready") == 0) {
    status->ready = is_on(value);
  } else if (strcasecmp(name, "wsrep_local_state") == 0) {
    status->local_state = atoi(value);
  } else if (strcasecmp(name, "wsrep_cluster_state_uuid") == 0) {
    status->cluster_uuid = value;
  } else if (strcasecmp(name, "wsrep_gcomm_uuid") == 0) {
    status->node_uuid = value;
  } else if (strcasecmp(name, "wsrep_incoming_addresses") == 0) {
    status->members = mysql_harness::split_string(value, ',', false);
  } else if (strcasecmp(name, "read_only") == 0) {
    status->read_only = !is_off(value);
  } else if (strcasecmp(name, "wsrep_reject_queries") == 0) {
    status->reject_queries = value;
  }
}

}  // namespace

bool is_wsrep_on(MySQLSession *session) {
  try {
    const auto row = session->query_one("SELECT @@GLOBAL.wsrep_on");
    return row && row->size() && (*row)[0] && is_on((*row)[0]);
  } catch (const MySQLSession::Error &e) {
    if (e.code() != ER_UNKNOWN_SYSTEM_VARIABLE) throw;
    return false;
  }
}

GaleraNodeStatus GaleraNodeStatus::query(MySQLSession *session) {
  GaleraNodeStatus status;
  status.reachable = true;
  try {
    session->query(kStatusQuery, [&status](const MySQLSession::Row &row) {
      if (row.size() == 2 && row[0] && row[1]) set(&status, row[0], row[1]);
      return true;
    });
  } catch (const MySQLSession::Error &e) {
    // a server without wsrep support has no wsrep_reject_queries: it
    // answered, and is reported as "not a Galera node"
    if (e.code() != ER_UNKNOWN_SYSTEM_VARIABLE) throw;
  }
  return status;
}

namespace {

// One statement for all a poll needs, and nothing that takes a privilege:
// SHOW REPLICA STATUS would (REPLICA MONITOR).
const char kReplicationStatusQuery[] =
    "SELECT VARIABLE_NAME, VARIABLE_VALUE"
    " FROM information_schema.GLOBAL_STATUS WHERE VARIABLE_NAME IN"
    " ('Slave_running', 'Slaves_running', 'Slaves_connected')"
    " UNION ALL SELECT 'read_only', @@GLOBAL.read_only"
    " UNION ALL SELECT 'gtid_current_pos', @@GLOBAL.gtid_current_pos"
    " UNION ALL SELECT 'log_bin', @@GLOBAL.log_bin"
    " UNION ALL SELECT 'gtid_strict_mode', @@GLOBAL.gtid_strict_mode";

void set(ReplicationNodeStatus *status, const char *name, const char *value) {
  if (strcasecmp(name, "Slave_running") == 0) {
    status->replicating = is_on(value);
  } else if (strcasecmp(name, "Slaves_running") == 0) {
    status->replications = atoi(value);
  } else if (strcasecmp(name, "Slaves_connected") == 0) {
    status->replicas = atoi(value);
  } else if (strcasecmp(name, "read_only") == 0) {
    status->read_only = !is_off(value);
  } else if (strcasecmp(name, "gtid_current_pos") == 0) {
    status->position = value;
  } else if (strcasecmp(name, "log_bin") == 0) {
    status->binary_log = !is_off(value);
  } else if (strcasecmp(name, "gtid_strict_mode") == 0) {
    status->gtid_strict_mode = !is_off(value);
  }
}

}  // namespace

ReplicationNodeStatus ReplicationNodeStatus::query(MySQLSession *session) {
  ReplicationNodeStatus status;
  status.reachable = true;
  session->query(kReplicationStatusQuery,
                 [&status](const MySQLSession::Row &row) {
                   if (row.size() == 2 && row[0] && row[1])
                     set(&status, row[0], row[1]);
                   return true;
                 });
  return status;
}

std::string ReplicationNodeStatus::settings_warning(
    bool may_take_writes) const {
  std::string warning;
  if (!binary_log && may_take_writes)
    warning =
        "it has no binary log (log_bin): no server can replicate from it "
        "when it is the primary, and its writes have no GTID for $asof";
  if (!gtid_strict_mode) {
    if (!warning.empty()) warning += "; ";
    warning +=
        "gtid_strict_mode is OFF: positions are compared by their sequence "
        "numbers, which only that keeps in order";
  }
  return warning;
}

std::string GaleraNodeStatus::unusable_reason() const {
  if (!reachable) return error.empty() ? "it doesn't answer" : error;
  if (!is_galera) return "it is not a Galera node";
  if (cluster_status != "Primary")
    return "it is outside the primary component (wsrep_cluster_status: " +
           cluster_status + ")";
  if (!ready) return "wsrep_ready is OFF";
  if (local_state != kStateSynced && local_state != kStateDonor)
    return "it is not synced (wsrep_local_state: " +
           std::to_string(local_state) + ")";
  if (reject_queries != "NONE")
    return "wsrep_reject_queries is " + reject_queries;
  return {};
}

}  // namespace collector
