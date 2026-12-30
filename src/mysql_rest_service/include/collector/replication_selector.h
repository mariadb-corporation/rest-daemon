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

#ifndef ROUTER_SRC_MYSQL_REST_SERVICE_INCLUDE_COLLECTOR_REPLICATION_SELECTOR_H_
#define ROUTER_SRC_MYSQL_REST_SERVICE_INCLUDE_COLLECTOR_REPLICATION_SELECTOR_H_

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "collector/failover_selector.h"

namespace collector {

/**
 * Chooses the nodes for a primary with asynchronous replicas
 * (failover_mode=replication, PLAN.md Milestone 7). It follows a promotion,
 * it doesn't make one.
 *
 * Writes go to the primary: the node of the read-write list that is not
 * read-only and replicates from nobody. It stays the writer while it is one:
 * a second such node, an old primary that came back, is an error and not
 * used. Without a writer the primary with the most replicas takes the
 * writes, then the one with the newest position, then the first in the
 * list; but not one that nobody replicates from and that lacks transactions
 * another node has: that is an old primary, too.
 *
 * Reads go to the nodes of the read-only list that replicate; when none
 * does, to every one that answers (old data is what there is then); then to
 * the writer.
 */
class ReplicationSelector : public FailoverSelector {
 public:
  using NodeState = FailoverNodeState;
  using Snapshot = FailoverSnapshot;

  ReplicationSelector(const std::vector<Node> &read_write,
                      const std::vector<Node> &read_only);

  std::vector<Node> nodes() const override;
  int update(const Node &node, const FailoverNodeStatus &status,
             Clock::time_point now) override;
  std::shared_ptr<const Snapshot> snapshot() const override {
    return snapshot_;
  }

 private:
  struct Entry : NodeState {
    /// what the log last said about the node; empty: usable
    std::string logged_reason;
  };

  void choose();
  /// The primary to send the writes to when there is no writer; nullptr:
  /// none.
  const Entry *choose_writer() const;
  /// A reachable node that has transactions `entry` lacks; nullptr: none.
  const Entry *node_ahead_of(const Entry &entry) const;
  void log_node_change(Entry *entry);
  void log_writer_change(const std::optional<Node> &writer,
                         bool complete) const;

  std::vector<Entry> entries_;
  std::optional<Node> writer_;
  std::shared_ptr<const Snapshot> snapshot_;
};

}  // namespace collector

#endif  // ROUTER_SRC_MYSQL_REST_SERVICE_INCLUDE_COLLECTOR_REPLICATION_SELECTOR_H_
