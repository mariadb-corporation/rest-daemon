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

#include "collector/replication_selector.h"

#include <algorithm>
#include <utility>

#include "mysql/harness/logging/logging.h"

IMPORT_LOG_FUNCTIONS()

namespace collector {

namespace {

using mrs::database::is_ahead;

std::shared_ptr<FailoverSnapshot> new_snapshot() {
  auto snapshot = std::make_shared<FailoverSnapshot>();
  snapshot->mode = "replication";
  return snapshot;
}

// what a node that answers is
const char *state_of(const ReplicationNodeStatus &status) {
  if (!status.is_replica()) return status.read_only ? "read-only" : "primary";
  return status.replicating ? "replica" : "replica, not replicating";
}

}  // namespace

ReplicationSelector::ReplicationSelector(const std::vector<Node> &read_write,
                                         const std::vector<Node> &read_only,
                                         Clock::duration max_lag,
                                         Clock::duration promotion_wait)
    : max_lag_{max_lag},
      promotion_wait_{promotion_wait},
      snapshot_{new_snapshot()} {
  const auto entry_of = [this](const Node &node) -> Entry & {
    if (auto *entry = find(node)) return *entry;
    return entries_.emplace_back(Entry{NodeState{node}});
  };
  for (const auto &node : read_write) entry_of(node).for_writes = true;
  for (const auto &node : read_only) entry_of(node).for_reads = true;
}

std::vector<ReplicationSelector::Node> ReplicationSelector::nodes() const {
  std::vector<Node> result;
  for (const auto &e : entries_) result.push_back(e.node);
  return result;
}

ReplicationSelector::Entry *ReplicationSelector::find(const Node &node) {
  for (auto &e : entries_)
    if (e.node == node) return &e;
  return nullptr;
}

int ReplicationSelector::update(const Node &node,
                                const FailoverNodeStatus &polled,
                                Clock::time_point now) {
  if (auto *entry = find(node)) {
    const auto &status = std::get<ReplicationNodeStatus>(polled);
    entry->status = status;
    entry->gtids = mrs::database::to_position(status.position);
    entry->position = status.position;
    entry->polled = true;
    entry->polled_at = now;
    entry->state = state_of(status);
    entry->server_read_only = status.read_only;
    log_settings(entry);
    choose(now);
  }
  return 1;
}

void ReplicationSelector::log_settings(Entry *entry) {
  const auto &status = *entry->status;
  std::string settings;
  if (status.reachable) {
    // a replica that never becomes the primary needs no binary log
    if (!status.binary_log && entry->for_writes)
      settings =
          "it has no binary log (log_bin): no server can replicate from it "
          "when it is the primary, and its writes have no GTID for $asof";
    if (!status.gtid_strict_mode) {
      if (!settings.empty()) settings += "; ";
      settings +=
          "gtid_strict_mode is OFF: positions are compared by their sequence "
          "numbers, which only that keeps in order";
    }
  } else {
    // nothing is known: what was said stays said
    settings = entry->logged_settings;
  }
  if (settings == entry->logged_settings) return;
  if (!settings.empty())
    log_warning("Failover: node %s: %s", entry->node.str().c_str(),
                settings.c_str());
  entry->logged_settings = std::move(settings);
}

const ReplicationSelector::Entry *
ReplicationSelector::node_ahead_of_old_primary(const Entry &primary) const {
  if (primary.status->replicas > 0) return nullptr;
  for (const auto &other : entries_) {
    if (&other == &primary || !other.status || !other.status->reachable)
      continue;
    if (is_ahead(other.gtids, primary.gtids)) return &other;
  }
  return nullptr;
}

const ReplicationSelector::Entry *ReplicationSelector::choose_writer() const {
  const Entry *best = nullptr;
  for (const auto &e : entries_) {
    if (!e.for_writes || !e.is_primary() || node_ahead_of_old_primary(e))
      continue;
    // the most replicas, then the newest position, then the first
    const bool better =
        !best || e.status->replicas > best->status->replicas ||
        (e.status->replicas == best->status->replicas &&
         is_ahead(e.gtids, best->gtids) && !is_ahead(best->gtids, e.gtids));
    if (better) best = &e;
  }
  return best;
}

void ReplicationSelector::log_node_change(Entry *entry) {
  // a node that doesn't answer is reported once, not for each of the errors
  // the attempts end with
  const std::string logged =
      entry->status->reachable ? entry->reason : "unreachable";
  if (logged == entry->logged_reason) return;

  if (entry->reason.empty()) {
    log_info("Failover: node %s is usable again", entry->node.str().c_str());
  } else if (entry->is_primary()) {
    // a second primary: writes that go there are lost to the others
    log_error("Failover: node %s is not used: %s", entry->node.str().c_str(),
              entry->reason.c_str());
  } else {
    log_warning("Failover: node %s is not used: %s", entry->node.str().c_str(),
                entry->reason.c_str());
  }
  entry->logged_reason = logged;
}

void ReplicationSelector::record_writer_position(Clock::time_point now) {
  if (!writer_ || max_lag_ == Clock::duration::zero()) return;
  const auto &position = find(*writer_)->gtids;
  // not more often than the limit can tell apart: the positions stay few,
  // whatever the check interval and the limit are
  const bool due = writer_positions_.empty() ||
                   now - writer_positions_.back().since >= max_lag_ / 128;
  if (due && (writer_positions_.empty() ||
              is_ahead(position, writer_positions_.back().position)))
    writer_positions_.push_back({now, position});
  // One that is older than max_lag stays: a replica that hasn't reached it
  // is behind by more, however long the writer had nothing to write since.
  while (writer_positions_.size() > 1 &&
         writer_positions_[1].since < now - max_lag_)
    writer_positions_.pop_front();
}

void ReplicationSelector::update_lag(Entry *replica) {
  const bool was_behind = replica->behind;
  // Slave_running is the default replication connection's. A replica over a
  // named one is measured all the same: that it has the writer's positions
  // shows that it replicates.
  const bool replicates =
      replica->reason.empty() &&
      (replica->status->replicating || replica->status->is_replica());
  replica->lag.reset();
  if (replica->is_primary()) {
    replica->behind = false;
  } else if (!replicates) {
    // it doesn't answer, or its replication is stopped for now: nothing is
    // known, the verdict stays
  } else if (!writer_positions_.empty()) {
    // the oldest position of the writer that the replica hasn't reached
    const auto &newest = writer_positions_.back();
    auto lacks = writer_positions_.end();
    if (is_ahead(newest.position, replica->gtids)) {
      lacks = std::find_if(writer_positions_.begin(), writer_positions_.end(),
                           [replica](const Seen &seen) {
                             return is_ahead(seen.position, replica->gtids);
                           });
    }
    // At the time of the replica's own poll: the polls of the other nodes
    // come in between, and a position the writer got after the replica
    // answered is not one the replica is known to lack.
    const auto lag = lacks == writer_positions_.end()
                         ? Clock::duration::zero()
                         : std::max(Clock::duration::zero(),
                                    replica->polled_at - lacks->since);
    replica->lag = std::chrono::duration_cast<std::chrono::milliseconds>(lag);
    // One that lacks even the oldest position known may be behind by much
    // more: it stays behind if it was.
    const bool at_least = lacks == writer_positions_.begin();
    replica->behind = lag > max_lag_ || (at_least && was_behind);
  }
  // else: no writer, or no limit: nothing is known, the verdict stays

  if (replica->behind == was_behind) return;
  if (replica->behind) {
    log_warning(
        "Failover: node %s is behind the writer by more than %lld s: it takes "
        "reads only when no other replica can",
        replica->node.str().c_str(),
        static_cast<long long>(
            std::chrono::duration_cast<std::chrono::seconds>(max_lag_)
                .count()));
  } else if (replicates) {
    log_info("Failover: node %s has caught up with the writer",
             replica->node.str().c_str());
  }
}

void ReplicationSelector::update_writer(Clock::time_point now, bool complete) {
  // The writer stays while it is a primary. And it gives way to a primary
  // that has replicas when it has none itself: then it is an old primary
  // that got the writes while the primary didn't answer.
  if (writer_) {
    const auto &writer = *find(*writer_);
    const bool has_rival = std::any_of(
        entries_.begin(), entries_.end(), [&writer](const Entry &e) {
          return &e != &writer && e.for_writes && e.is_primary() &&
                 e.status->replicas > 0 && writer.status->replicas == 0;
        });
    if (!writer.is_primary() || has_rival) {
      // It answers and takes no writes any more: a promotion has begun,
      // the new primary comes in a moment.
      if (!has_rival && writer.status->reachable)
        promotion_until_ = now + promotion_wait_;
      writer_.reset();
      writer_positions_.clear();
    }
  }
  // A new one is chosen once every node has answered or failed to: the
  // first primary to answer may be an old one.
  if (!writer_ && complete) {
    if (const auto *writer = choose_writer()) writer_ = writer->node;
  }
  if (writer_) promotion_until_.reset();
  record_writer_position(now);
}

std::string ReplicationSelector::unusable_reason(const Entry &e) const {
  const auto &status = *e.status;
  if (!status.reachable)
    return status.error.empty() ? "it doesn't answer" : status.error;
  if (!e.is_primary() || writer_ == e.node) return {};
  if (writer_)
    return "it is a second primary (not read-only, and it replicates from "
           "nobody): the writes go to " +
           writer_->str();
  if (const auto *ahead = e.for_writes ? node_ahead_of_old_primary(e) : nullptr)
    return "it is not read-only, but no node replicates from it and " +
           ahead->node.str() + " has transactions it lacks";
  return {};
}

void ReplicationSelector::choose(Clock::time_point now) {
  auto snapshot = new_snapshot();
  snapshot->complete = std::all_of(entries_.begin(), entries_.end(),
                                   [](const Entry &e) { return e.polled; });
  update_writer(now, snapshot->complete);
  snapshot->writer = writer_;
  snapshot->awaiting_writer = promotion_until_ && now < *promotion_until_;

  std::vector<Node> replicating;
  std::vector<Node> answering;
  for (auto &e : entries_) {
    if (!e.status) continue;
    e.reason = unusable_reason(e);
    log_node_change(&e);
    update_lag(&e);

    if (!e.reason.empty() || !e.for_reads || writer_ == e.node) continue;
    if (e.is_primary()) {
      // one that may take the writes is about to: the first round of polls
      // isn't over. One that the configuration gives no writes has the
      // newest data there is.
      if (!e.for_writes) replicating.push_back(e.node);
      continue;
    }
    // known to replicate: by the default connection's state, or (a named
    // connection, of which the server tells restd's account nothing) by a
    // lag that was measured
    const bool replicates = e.status->replicating || e.lag.has_value();
    (replicates && !e.behind ? replicating : answering).push_back(e.node);
  }
  log_writer_change(*snapshot_, *snapshot);

  snapshot->readers = std::move(replicating.empty() ? answering : replicating);
  snapshot->nodes.assign(entries_.begin(), entries_.end());
  snapshot_ = std::move(snapshot);
}

}  // namespace collector
