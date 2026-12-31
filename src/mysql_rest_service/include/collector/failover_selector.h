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

#ifndef ROUTER_SRC_MYSQL_REST_SERVICE_INCLUDE_COLLECTOR_FAILOVER_SELECTOR_H_
#define ROUTER_SRC_MYSQL_REST_SERVICE_INCLUDE_COLLECTOR_FAILOVER_SELECTOR_H_

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "mysql/harness/destination.h"

namespace mysqlrouter {
class MySQLSession;
}

namespace collector {

/**
 * What one poll of a node returned (Galera failover, PLAN.md Milestone 6).
 */
struct GaleraNodeStatus {
  bool reachable{false};
  /// why the node didn't answer the poll
  std::string error;
  /// the server has the wsrep status and variables
  bool is_galera{false};
  /// wsrep_cluster_status
  std::string cluster_status;
  /// wsrep_local_state: 4 Synced, 2 Donor/Desynced
  int local_state{0};
  /// wsrep_ready
  bool ready{false};
  /// @@wsrep_reject_queries
  std::string reject_queries;
  /// @@read_only
  bool read_only{false};
  /// wsrep_cluster_state_uuid
  std::string cluster_uuid;
  /// wsrep_gcomm_uuid: the same for every address the node is reached at
  std::string node_uuid;
  /// wsrep_incoming_addresses: host:port of each member, as it advertises
  /// itself; the port is 0 when the node doesn't know it
  std::vector<std::string> members;

  bool synced() const { return local_state == kStateSynced; }

  /// Asks a server for its status, in one statement. Throws when the
  /// statement fails; a server without wsrep support is "not a Galera node".
  static GaleraNodeStatus query(mysqlrouter::MySQLSession *session);

  /**
   * Why the node can't take statements; empty when it can.
   *
   * A donor (state 2) stays usable: a healthy node is one for a moment each
   * time another node rejoins (M6.0).
   */
  std::string unusable_reason() const;

  static constexpr int kStateDonor = 2;
  static constexpr int kStateSynced = 4;
};

/// Whether the server is a node of a Galera Cluster: @@wsrep_on. Not the
/// wsrep status: a server built with Galera has that without a cluster. A
/// server without Galera has no such variable; other errors are thrown.
bool is_wsrep_on(mysqlrouter::MySQLSession *session);

/**
 * What one poll of a node returned, for a primary with replicas
 * (failover_mode=replication, PLAN.md Milestone 7). All of it is what an
 * account without privileges may read.
 */
struct ReplicationNodeStatus {
  bool reachable{false};
  /// why the node didn't answer the poll
  std::string error;
  /// @@read_only
  bool read_only{false};
  /// Slaves_running: the replications the node has configured and started
  int replications{0};
  /// Slave_running: both threads run and the primary is connected. It stays
  /// ON for slave_net_timeout after the primary is cut off the network.
  bool replicating{false};
  /// Slaves_connected: the replicas that replicate from the node
  int replicas{0};
  /// @@gtid_current_pos
  std::string position;
  /// @@log_bin: without the binary log no server replicates from it and
  /// its writes have no GTID
  bool binary_log{true};
  /// @@gtid_strict_mode: what keeps the sequence numbers of a domain in
  /// order, by which positions are compared
  bool gtid_strict_mode{true};

  /// It replicates from another server: a replica, whatever read_only says.
  bool is_replica() const { return replications > 0; }
  /// It takes writes and replicates from nobody.
  bool is_primary() const { return reachable && !read_only && !is_replica(); }

  /// What of the server's settings the failover counts on and doesn't
  /// find; empty: they fit. `may_take_writes`: it may become the primary (a
  /// replica that never does needs no binary log).
  std::string settings_warning(bool may_take_writes) const;

  /// Asks a server for its status, in one statement. Throws when the
  /// statement fails.
  static ReplicationNodeStatus query(mysqlrouter::MySQLSession *session);
};

/// What a poll returned, of the mode the monitor runs in.
using FailoverNodeStatus =
    std::variant<GaleraNodeStatus, ReplicationNodeStatus>;

/// What is known of a node, as the selector of the mode publishes it.
struct FailoverNodeState {
  mysql_harness::Destination node;
  bool for_writes{false};
  bool for_reads{false};
  /// a poll of the node was recorded; not yet at startup
  bool polled{false};
  /// what the node is by its last poll, in the mode's words (the status
  /// endpoint's "state" of a usable node)
  std::string state;
  /// @@read_only at the last poll
  bool server_read_only{false};
  /// why the node isn't used: by its own status, or by what the others
  /// say; empty (with a status): usable
  std::string reason;
  /// not configured: found in the cluster's member list
  bool discovered{false};
  /// the GTID position at the last poll; empty: the mode has none
  std::string position;
  /// a replica: by how long it is behind the writer; unset: not known
  std::optional<std::chrono::milliseconds> lag;
};

/// What the daemon's connections go by. Immutable once published.
struct FailoverSnapshot {
  using Node = mysql_harness::Destination;

  /// failover_mode
  const char *mode{"galera"};
  std::optional<Node> writer;
  /// empty: reads go to the writer
  std::vector<Node> readers;
  /// every node was polled at least once
  bool complete{false};
  /// No writer, but one is about to come: the writer was made read-only a
  /// moment ago, as a promotion begins. A request waits for it.
  bool awaiting_writer{false};
  /// every node, in the order of the selector's nodes()
  std::vector<FailoverNodeState> nodes;

  /// Whether reads go to the node: a reader, or the writer without readers.
  bool takes_reads(const Node &node) const;
  /// The failover state as the status endpoint serves it.
  std::string to_json() const;
};

/**
 * Chooses the nodes the daemon's connections go to, from the polls of the
 * nodes. No threads and no clock of its own: FailoverMonitor feeds it, under
 * its lock. What a poll asks and how a node is chosen is the mode's.
 */
class FailoverSelector {
 public:
  using Node = mysql_harness::Destination;
  using Clock = std::chrono::steady_clock;

  virtual ~FailoverSelector() = default;

  /// The nodes to poll. May change with update().
  virtual std::vector<Node> nodes() const = 0;
  /// Records a poll of the node and chooses again. Returns after how many
  /// check intervals the node is to be polled again.
  virtual int update(const Node &node, const FailoverNodeStatus &status,
                     Clock::time_point now) = 0;
  virtual std::shared_ptr<const FailoverSnapshot> snapshot() const = 0;
  /// The nodes to poll now, not at their next turn.
  virtual std::vector<Node> take_rechecks() { return {}; }

 protected:
  /// writer_wait: for how long after the writer stepped down the snapshot
  /// says that another one is about to come (awaiting_writer)
  explicit FailoverSelector(Clock::duration writer_wait = {})
      : writer_wait_{writer_wait} {}

  /// The writer is in service and takes no writes any more: who moves the
  /// writes made it read-only, the new writer comes in a moment.
  void writer_stepped_down(Clock::time_point now) {
    awaiting_until_ = now + writer_wait_;
  }
  /// No node is left that could take the writes: nothing to wait for.
  void writer_not_expected() { awaiting_until_.reset(); }
  /// Whether a new writer is still waited for, for the snapshot.
  bool awaiting_writer(bool has_writer, Clock::time_point now) {
    if (has_writer) awaiting_until_.reset();
    return awaiting_until_ && now < *awaiting_until_;
  }

  /// Says in the log that the writes go elsewhere, or nowhere, or that the
  /// requests wait for where they will go: from `previous` to `next`, of
  /// which the writer and what is said about it are needed.
  static void log_writer_change(const FailoverSnapshot &previous,
                                const FailoverSnapshot &next);

 private:
  const Clock::duration writer_wait_;
  std::optional<Clock::time_point> awaiting_until_;
};

}  // namespace collector

#endif  // ROUTER_SRC_MYSQL_REST_SERVICE_INCLUDE_COLLECTOR_FAILOVER_SELECTOR_H_
