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

#ifndef ROUTER_SRC_MYSQL_REST_SERVICE_INCLUDE_COLLECTOR_GALERA_SELECTOR_H_
#define ROUTER_SRC_MYSQL_REST_SERVICE_INCLUDE_COLLECTOR_GALERA_SELECTOR_H_

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "collector/failover_selector.h"

namespace collector {

/**
 * Chooses the nodes the daemon's connections go to, from the polls of the
 * configured nodes. No threads and no clock of its own: FailoverMonitor feeds
 * it.
 *
 * Writes go to one node, the first usable one in the order of the read-write
 * list, so that daemons with the same list choose the same node. A node that
 * returns takes the writes back only after `failback_delay` of being usable.
 * Reads go to the usable nodes of the read-only list, Synced ones first.
 */
class GaleraSelector : public FailoverSelector {
 public:
  using NodeState = FailoverNodeState;
  using Snapshot = FailoverSnapshot;

  /**
   * discover_nodes: also use the members of the cluster that aren't
   * configured (failover_discover_nodes). They come after the configured
   * nodes, sorted by address: they take reads, if the configuration has
   * nodes for reads, and writes only when no configured node can. A member
   * is dropped when no usable node lists it any more.
   *
   * writer_switch_wait: for how long after the writer was made read-only
   * the snapshot says that another node is about to take the writes
   * (awaiting_writer). It is for clusters that are run with one writable
   * node: who moves the writes makes the old one read-only first.
   */
  GaleraSelector(const std::vector<Node> &read_write,
                 const std::vector<Node> &read_only,
                 Clock::duration failback_delay, bool discover_nodes = false,
                 Clock::duration writer_switch_wait = {});

  /// The nodes to poll: the read-write list, then what the read-only list
  /// adds, then the discovered ones. The last part changes with update().
  std::vector<Node> nodes() const override;

  /// how many check intervals lie between two polls of a discovered node
  /// that isn't usable
  static constexpr int kUnusableMemberIntervals = 30;

  /**
   * Records a poll of the node and chooses again. A node that is not (or no
   * longer) one of nodes() is ignored.
   *
   * Returns after how many check intervals the node is to be polled again:
   * 1, but more for a discovered node that isn't usable. It is often one
   * that never is: an address the daemon doesn't reach, or a second one of
   * a node it knows.
   */
  int update(const Node &node, const GaleraNodeStatus &status,
             Clock::time_point now);
  int update(const Node &node, const FailoverNodeStatus &status,
             Clock::time_point now) override {
    return update(node, std::get<GaleraNodeStatus>(status), now);
  }

  std::shared_ptr<const Snapshot> snapshot() const override {
    return snapshot_;
  }

  /**
   * The discovered nodes that could be used again by what the other nodes
   * say, and are to be polled now: they were polled rarely, their status is
   * old, and they stay unused until it is a new one.
   */
  std::vector<Node> take_rechecks() override {
    return std::exchange(recheck_, {});
  }

 private:
  struct Entry : NodeState {
    /// the last poll; none yet at startup
    std::optional<GaleraNodeStatus> status;
    /// why the node can't take statements, by its own status; empty: it can
    std::string own_reason;
    /// what the log last said about the node; empty: usable, unset: nothing
    /// yet. A configured node is expected to be usable, a discovered one is
    /// reported with what its first poll finds.
    std::optional<std::string> logged_reason{std::string{}};
    /// since when the node can take writes; unset: it can't
    std::optional<Clock::time_point> writable_since;
  };

  void choose(Clock::time_point now, const Node &polled);
  /// adds and drops the discovered nodes, by the members the nodes report
  void discover(const std::string &cluster_uuid);
  std::string cluster_uuid() const;
  /// The entry before `entry` that is the same node, reached at another
  /// address (the node's id tells); nullptr: there is none.
  const Entry *alias_of(const Entry &entry) const;
  /// where the node is in entries_
  std::optional<size_t> index_of(const Node &node) const;
  std::optional<size_t> choose_writer(Clock::time_point now) const;
  void log_node_change(Entry *entry);

  std::vector<Entry> entries_;
  Clock::duration failback_delay_;
  const Clock::duration writer_switch_wait_;
  /// until when a new writer is waited for: the writer was made read-only
  std::optional<Clock::time_point> writer_switch_until_;
  const bool discover_nodes_;
  /// the configuration has nodes for reads
  bool has_readers_{false};
  /// by its address: the discovered nodes come and go in entries_
  std::optional<Node> writer_;
  /// see take_rechecks()
  std::vector<Node> recheck_;
  std::shared_ptr<const Snapshot> snapshot_{std::make_shared<Snapshot>()};
};

}  // namespace collector

#endif  // ROUTER_SRC_MYSQL_REST_SERVICE_INCLUDE_COLLECTOR_GALERA_SELECTOR_H_
