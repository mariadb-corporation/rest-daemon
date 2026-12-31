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

#ifndef ROUTER_SRC_MYSQL_REST_SERVICE_INCLUDE_COLLECTOR_FAILOVER_MONITOR_H_
#define ROUTER_SRC_MYSQL_REST_SERVICE_INCLUDE_COLLECTOR_FAILOVER_MONITOR_H_

#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "collector/failover_selector.h"
#include "mrs/interface/ssl_configuration.h"
#include "secure_string.h"  // NOLINT(build/include_subdir)

namespace collector {

/**
 * Polls one node. Each node has its own probe, used by one thread.
 */
class FailoverNodeProbe {
 public:
  virtual ~FailoverNodeProbe() = default;

  /// Never throws: a node that can't be asked is reported as not reachable.
  virtual FailoverNodeStatus check() = 0;
};

/**
 * Follows the state of the configured nodes (PLAN.md Milestones 6 and 7):
 * one thread per node polls it and feeds the selector of the mode. Readers
 * take the selector's last snapshot, they never wait for a poll.
 */
class FailoverMonitor {
 public:
  using Node = FailoverSelector::Node;
  using Snapshot = FailoverSnapshot;
  /// what the nodes are: a Galera Cluster, or a primary with replicas
  enum class Mode { kGalera, kReplication };
  using ProbeFactory =
      std::function<std::unique_ptr<FailoverNodeProbe>(const Node &)>;

  struct Options {
    /// time between two polls of a node
    std::chrono::milliseconds check_interval;
    /// connect and read timeout of a poll (the client library takes seconds)
    std::chrono::seconds check_timeout;
    /// how long a returning node must be usable before it takes the writes
    std::chrono::milliseconds failback_delay;
    /// also use the members of the cluster that aren't configured
    bool discover_nodes{false};
    Mode mode{Mode::kGalera};
    /// kReplication: how far behind the writer a replica may be and still
    /// take reads; 0: any
    std::chrono::milliseconds max_replica_lag{0};
  };

  /// The account and TLS settings the polls connect with.
  struct Account {
    std::string user;
    mysql_harness::SecureString password;
    mrs::SslConfiguration ssl;
  };

  FailoverMonitor(const std::vector<Node> &read_write,
                  const std::vector<Node> &read_only, const Options &options,
                  ProbeFactory probe_factory);
  ~FailoverMonitor();

  /// The probes of the daemon: a connection to the node, kept between polls.
  /// `mode` is the monitor's (Options::mode): it says what a poll asks.
  static ProbeFactory session_probes(const Account &account,
                                     std::chrono::seconds check_timeout,
                                     Mode mode);

  using PositionObserver =
      std::function<void(const Node &, const std::string &position)>;
  /// Who is told each position a poll returns (Mode::kReplication), from
  /// the node's poll thread. To set before start().
  void set_position_observer(PositionObserver observer) {
    position_observer_ = std::move(observer);
  }

  /// Starts the polls, unless stop() came first.
  void start();
  /// Ends the polls and every wait_for(); the last snapshot stays readable.
  void stop();
  /// After stop(): start() works again.
  void reset();

  std::shared_ptr<const Snapshot> snapshot() const;

  /**
   * The snapshot, once `wanted` holds for it; the current one if that takes
   * longer than max_wait() or the monitor is stopped.
   */
  std::shared_ptr<const Snapshot> wait_for(
      const std::function<bool(const Snapshot &)> &wanted) const;

  /// Long enough for a node that died to be left and another one chosen.
  std::chrono::milliseconds max_wait() const;

  /// Polls the node now instead of at its next turn (a request failed on it).
  void check_now(const Node &node);
  /// Returns once the poll that check_now() asked for of the node that takes
  /// the writes has been taken in, at the latest after max_wait(): the
  /// snapshot then says what became of the writer a request failed on. The
  /// polls of other nodes are not waited for.
  void wait_for_checks() const;

 private:
  /// A node and the thread that polls it.
  struct Watch {
    Node node;
    std::unique_ptr<FailoverNodeProbe> probe;
    bool check_requested{false};
    /// check_now() asked for a poll, and none has begun since
    bool check_awaited{false};
    /// the poll that runs began after a check_now(): wait_for_checks() waits
    /// for it. A check_now() that comes while it runs is awaited anew, as the
    /// poll may have asked the node before what that one reports.
    bool check_answering{false};
    /// the node left the member list: the thread ends
    bool removed{false};
    /// the thread has left its loop
    bool done{false};
    std::thread thread;
  };

  void run(Watch *watch);
  /// the watch's thread is to end. With mutex_ held.
  bool leaving(const Watch &watch) const {
    return state_ != State::kRunning || watch.removed;
  }
  /// Brings the watches in line with the selector's nodes. With mutex_ held.
  void sync_watches();

  const Options options_;
  const ProbeFactory probe_factory_;
  PositionObserver position_observer_;
  mutable std::mutex mutex_;
  mutable std::condition_variable changed_;  // a new snapshot, or stopped
  std::condition_variable wake_;             // check_now(), or stopped
  const std::unique_ptr<FailoverSelector> selector_;
  /// unique_ptr: the threads keep a pointer to their watch
  std::vector<std::unique_ptr<Watch>> watches_;
  /// kStopped: start() does nothing until reset()
  enum class State { kIdle, kRunning, kStopped };
  State state_{State::kIdle};
};

}  // namespace collector

#endif  // ROUTER_SRC_MYSQL_REST_SERVICE_INCLUDE_COLLECTOR_FAILOVER_MONITOR_H_
