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

#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "collector/failover_selector.h"
#include "mrs/database/helper/gtid.h"

namespace collector {

/**
 * Chooses the nodes for a primary with asynchronous replicas
 * (failover_mode=replication, PLAN.md Milestone 7). It follows a promotion,
 * it doesn't make one.
 *
 * Writes go to the primary: the node of the read-write list that is not
 * read-only and replicates from nobody. It stays the writer while it is one:
 * a second such node, an old primary that came back, is an error and not
 * used; unless that one has replicas and the writer has none, then the
 * writes move there. Without a writer the primary with the most replicas takes
 * the writes, then the one with the newest position, then the first in the
 * list; but not one that nobody replicates from and that lacks transactions
 * another node has: that is an old primary, too.
 *
 * Reads go to the nodes of the read-only list that replicate and are not
 * behind the writer by more than `max_lag`; when there is none, to every
 * one that answers (old data is what there is then); then to the writer.
 *
 * How far a replica is behind is not something the daemon's accounts can
 * ask (Seconds_Behind_Master takes a privilege). The polls tell: the
 * writer's positions are kept with the time each was first seen, and a
 * replica is behind by the age of the oldest of them it hasn't reached. To
 * the check interval's precision, and never more than max_lag is known.
 * The positions are those of the current writer since it took the writes:
 * after the daemon's start or a promotion a replica that lacks even the
 * first of them is behind by an unknown time. It keeps the verdict it had,
 * which at the daemon's start is "not behind", until max_lag has passed.
 *
 * What the rules take for granted:
 * - A replica is read-only. One that is not, and whose replication is
 *   stopped or broken, answers a poll as a primary does.
 * - A replica uses the default replication connection: Slave_running says
 *   nothing of a named one, and such a replica takes reads only when no
 *   other replicates.
 * - "Has transactions another lacks" compares sequence numbers per domain
 *   (see GtidSet::contains()). A replica with writes of its own, or with a
 *   domain of its own, looks ahead of a primary: one that no node
 *   replicates from then takes no writes.
 * - Slaves_connected counts every replica, also one that isn't configured
 *   here.
 * - Only the first writer waits for every node's first poll, up to the
 *   check timeout of one that doesn't answer. Later choices go by the last
 *   poll of each node, which is up to a check interval old.
 */
class ReplicationSelector : public FailoverSelector {
 public:
  using NodeState = FailoverNodeState;
  using Snapshot = FailoverSnapshot;

  /**
   * max_lag: how far behind the writer a replica may be and still take
   * reads (failover_max_replica_lag); 0: any.
   * promotion_wait: for how long after the writer was made read-only
   * requests wait for the new one (Snapshot::awaiting_writer).
   */
  ReplicationSelector(const std::vector<Node> &read_write,
                      const std::vector<Node> &read_only,
                      Clock::duration max_lag = {},
                      Clock::duration promotion_wait = {});

  std::vector<Node> nodes() const override;
  int update(const Node &node, const FailoverNodeStatus &status,
             Clock::time_point now) override;
  std::shared_ptr<const Snapshot> snapshot() const override {
    return snapshot_;
  }

 private:
  struct Entry : NodeState {
    /// the last poll; none yet at startup
    std::optional<ReplicationNodeStatus> status;
    /// status->position, parsed
    mrs::database::GtidSets gtids;
    /// what the log last said about the node; empty: usable
    std::string logged_reason;
    /// what the log last said of the server's settings; empty: they fit
    std::string logged_settings;
    /// behind the writer by more than max_lag, as far as is known
    bool behind{false};
    /// its lag was measured, and it is a replica since: it replicates,
    /// whatever Slave_running says (a named connection). Kept, like `behind`,
    /// while the lag isn't known (no writer).
    bool measured{false};
    /// when the last poll was taken in
    Clock::time_point polled_at;

    bool is_primary() const { return status && status->is_primary(); }
  };

  void choose(Clock::time_point now);
  /// Names in the log, once, a setting of the server that the failover
  /// counts on and can't require: the node is used all the same.
  static void log_settings(Entry *entry);
  /// Keeps or drops the writer, chooses a new one, and notes a promotion
  /// that has begun.
  void update_writer(Clock::time_point now, bool complete);
  /// keeps the writer's positions of the last max_lag
  void record_writer_position(Clock::time_point now);
  /// Why the node isn't used; empty: it is usable.
  std::string unusable_reason(const Entry &entry) const;
  /// Sets the replica's lag and whether it is behind, and says a change of
  /// that in the log.
  void update_lag(Entry *replica);
  Entry *find(const Node &node);
  /// The primary to send the writes to when there is no writer; nullptr:
  /// none.
  const Entry *choose_writer() const;
  /// For a primary that no node replicates from: a node that answers and
  /// has transactions it lacks. Then it is an old primary that came back,
  /// not one to send writes to. nullptr: there is none.
  const Entry *node_ahead_of_old_primary(const Entry &primary) const;
  void log_node_change(Entry *entry);

  /// A position of the writer, and when a poll first returned it.
  struct Seen {
    Clock::time_point since;
    mrs::database::GtidSets position;
  };

  std::vector<Entry> entries_;
  const Clock::duration max_lag_;
  const Clock::duration promotion_wait_;
  std::optional<Node> writer_;
  /// The writer's positions, oldest first: those of the last max_lag_ and
  /// one before. Empty without a writer or a limit.
  std::deque<Seen> writer_positions_;
  /// until when a new writer is waited for: the writer was made read-only
  std::optional<Clock::time_point> promotion_until_;
  std::shared_ptr<const Snapshot> snapshot_;
};

}  // namespace collector

#endif  // ROUTER_SRC_MYSQL_REST_SERVICE_INCLUDE_COLLECTOR_REPLICATION_SELECTOR_H_
