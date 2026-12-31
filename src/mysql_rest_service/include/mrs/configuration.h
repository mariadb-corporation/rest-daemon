/*
  Copyright (c) 2021, 2026, Oracle and/or its affiliates.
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

#ifndef ROUTER_SRC_REST_MRS_SRC_MRS_CONFIG_H_
#define ROUTER_SRC_REST_MRS_SRC_MRS_CONFIG_H_

#include <chrono>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <mysql.h>

#include "collector/destination_provider.h"
#include "helper/plugin_monitor.h"
#include "mysql/harness/make_shared_ptr.h"

#include "secure_string.h"  // NOLINT(build/include_subdir)

namespace collector {
class FailoverMonitor;
}  // namespace collector

namespace mrs {

enum Authentication { kAuthenticationNone, kAuthenticationBasic2Server };

constexpr const char *kHostOnResolveFailed = "unknown";

class Configuration {
 public:  // Option fetched from configuration file
  std::string mysql_user_;
  mysql_harness::SecureString mysql_user_password_;
  std::string mysql_user_data_access_;
  mysql_harness::SecureString mysql_user_data_access_password_;

  std::chrono::milliseconds metadata_refresh_interval_;

  // restd: backend destinations (comma-separated), replacing upstream's
  // mysql_read_{write,only}_route options that pointed at routing plugins.
  std::string destinations_ro_;
  std::string destinations_rw_;
  // restd: the `rest_daemon` row's UUID (canonical text); upstream's
  // router_id was an integer
  std::string rest_daemon_id_;
  // restd: the REST metadata schema this instance serves
  std::string metadata_schema_;
  // restd: failover of the daemon's own connections (PLAN.md Milestones 6
  // and 7)
  enum class FailoverMode { kNone, kGalera, kReplication };
  FailoverMode failover_mode_{FailoverMode::kNone};
  std::chrono::milliseconds failover_check_interval_;
  std::chrono::seconds failover_check_timeout_;
  std::chrono::milliseconds failover_failback_delay_;
  // reads wait until their node has applied what the cluster committed
  bool failover_sync_reads_{true};
  // the connections of the pools are set up for that
  bool failover_syncs_reads() const {
    return failover_mode_ == FailoverMode::kGalera && failover_sync_reads_;
  }
  // also use the members of the cluster that aren't configured
  bool failover_discover_nodes_{false};
  // how far behind the primary a replica may be and still take reads; 0: any
  std::chrono::milliseconds failover_max_replica_lag_{0};
  // the realm of the [rest_daemon] section, where the failover status is
  // served too; unset: no status API configured, or one without a realm
  std::optional<std::string> status_realm_;
  std::optional<std::string> router_name_;
  uint32_t default_mysql_cache_instances_;
  uint32_t http_port_;

  // how many seconds the schema monitor should wait before starting, for the
  // "mysql_user_data_access"  user to get a proper access granted
  std::chrono::seconds wait_for_metadata_schema_access_;

  // show the "in_development" services for this developer
  std::string developer_;
  std::string developer_debug_port_;

 public:  // Options fetched from other plugins
  bool is_https_;

  std::shared_ptr<collector::DestinationProvider> provider_rw_;
  std::shared_ptr<collector::DestinationProvider> provider_ro_;
  // restd: set with a failover_mode; the providers above read from it
  std::shared_ptr<collector::FailoverMonitor> failover_monitor_;
  std::string jwt_secret_;
  mysql_harness::MakeSharedPtr<helper::PluginMonitor> service_monitor_;
};

}  // namespace mrs

#endif  // ROUTER_SRC_REST_MRS_SRC_MRS_CONFIG_H_
