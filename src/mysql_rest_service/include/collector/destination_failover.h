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

#ifndef ROUTER_SRC_MYSQL_REST_SERVICE_INCLUDE_COLLECTOR_DESTINATION_FAILOVER_H_
#define ROUTER_SRC_MYSQL_REST_SERVICE_INCLUDE_COLLECTOR_DESTINATION_FAILOVER_H_

#include <atomic>
#include <memory>
#include <vector>

#include "collector/destination_provider.h"
#include "collector/failover_monitor.h"

namespace collector {

/**
 * The node for a new connection, as the Galera monitor sees the cluster:
 * the writer for read-write connections; for read-only ones the usable
 * readers in turn, and the writer when there are none.
 */
class DestinationFailover : public DestinationProvider {
 public:
  enum class Role { kReadWrite, kReadOnly };

  DestinationFailover(std::shared_ptr<FailoverMonitor> monitor, Role role,
                      const SslConfiguration &ssl)
      : monitor_{std::move(monitor)}, role_{role}, ssl_{ssl} {}

  /// With a wait mode: up to the monitor's max_wait() for a usable node.
  std::optional<Node> get_node(const WaitingOp wait) override;
  /// whether a connection to the node may still be used
  bool is_node_supported(const Node &node) override;
  const SslConfiguration &get_ssl_configuration() override { return ssl_; }
  bool is_dynamic() const override { return true; }
  void report_failure(const Node &node) override { monitor_->check_now(node); }
  void wait_for_reported() override { monitor_->wait_for_checks(); }

 private:
  /// The nodes of this role: the readers; without one, and for writes, the
  /// writer.
  std::vector<Node> candidates(const FailoverMonitor::Snapshot &snapshot) const;
  /// candidates() isn't empty
  bool has_candidates(const FailoverMonitor::Snapshot &snapshot) const;
  std::optional<Node> pick(const FailoverMonitor::Snapshot &snapshot);

  const std::shared_ptr<FailoverMonitor> monitor_;
  const Role role_;
  const SslConfiguration ssl_;
  std::atomic<uint32_t> next_reader_{0};
};

}  // namespace collector

#endif  // ROUTER_SRC_MYSQL_REST_SERVICE_INCLUDE_COLLECTOR_DESTINATION_FAILOVER_H_
