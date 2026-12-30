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
    entry->polled = true;
    entry->state = state_of(status);
    entry->server_read_only = status.read_only;
    choose(now);
  }
  return 1;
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
  if (!writer_ || max_lag_ == Clock::duration::zero()) {
    writer_positions_.clear();
    return;
  }
  const auto &position = find(*writer_)->gtids;
  if (writer_positions_.empty() ||
      is_ahead(position, writer_positions_.back().position))
    writer_positions_.push_back({now, position});
  // One that is older than max_lag stays: a replica that hasn't reached it
  // is behind by more, however long the writer had nothing to write since.
  while (writer_positions_.size() > 1 &&
         writer_positions_[1].since < now - max_lag_)
    writer_positions_.pop_front();
}

std::optional<ReplicationSelector::Clock::duration> ReplicationSelector::lag_of(
    const Entry &replica, Clock::time_point now) const {
  if (writer_positions_.empty()) return {};
  for (const auto &seen : writer_positions_) {
    if (is_ahead(seen.position, replica.gtids)) return now - seen.since;
  }
  return Clock::duration::zero();
}

void ReplicationSelector::choose(Clock::time_point now) {
  auto snapshot = new_snapshot();
  snapshot->complete = std::all_of(entries_.begin(), entries_.end(),
                                   [](const Entry &e) { return e.polled; });

  // The writer stays while it is a primary. A new one is chosen once every
  // node has answered or failed to: the first primary to answer may be an
  // old one.
  // And it gives way to a primary that has replicas when it has none
  // itself: then it is an old primary that got the writes while the
  // primary didn't answer.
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
      if (!has_rival && writer.status->reachable) promotion_since_ = now;
      writer_.reset();
      writer_positions_.clear();
    }
  }
  if (!writer_ && snapshot->complete) {
    if (const auto *writer = choose_writer()) writer_ = writer->node;
  }
  snapshot->writer = writer_;
  if (writer_ ||
      (promotion_since_ && now - *promotion_since_ >= promotion_wait_))
    promotion_since_.reset();
  snapshot->awaiting_writer = promotion_since_.has_value();
  record_writer_position(now);

  std::vector<Node> replicating;
  std::vector<Node> answering;
  for (auto &e : entries_) {
    if (!e.status) continue;
    const auto &status = *e.status;
    e.reason.clear();
    if (!status.reachable) {
      e.reason = status.error.empty() ? "it doesn't answer" : status.error;
    } else if (e.is_primary() && !(writer_ == e.node)) {
      if (writer_) {
        e.reason =
            "it is a second primary (not read-only, and it replicates "
            "from nobody): the writes go to " +
            writer_->str();
      } else if (const auto *ahead =
                     e.for_writes ? node_ahead_of_old_primary(e) : nullptr) {
        e.reason = "it is not read-only, but no node replicates from it and " +
                   ahead->node.str() + " has transactions it lacks";
      }
    }
    log_node_change(&e);

    e.position = status.position;
    e.lag.reset();
    bool behind = false;
    if (e.reason.empty() && status.replicating) {
      if (const auto lag = lag_of(e, now)) {
        e.lag = std::chrono::duration_cast<std::chrono::milliseconds>(*lag);
        behind = *lag > max_lag_;
      }
    }
    if (behind != e.logged_behind) {
      if (behind)
        log_warning(
            "Failover: node %s is behind the writer by more than %lld s: it "
            "takes reads only when no other replica can",
            e.node.str().c_str(),
            static_cast<long long>(
                std::chrono::duration_cast<std::chrono::seconds>(max_lag_)
                    .count()));
      else if (e.reason.empty() && status.replicating)
        log_info("Failover: node %s has caught up with the writer",
                 e.node.str().c_str());
      e.logged_behind = behind;
    }

    if (!e.reason.empty() || !e.for_reads || writer_ == e.node) continue;
    if (e.is_primary()) {
      // one that may take the writes is about to: the first round of polls
      // isn't over. One that the configuration gives no writes has the
      // newest data there is.
      if (!e.for_writes) replicating.push_back(e.node);
      continue;
    }
    (status.replicating && !behind ? replicating : answering).push_back(e.node);
  }
  log_writer_change(*snapshot_, snapshot->writer, snapshot->complete);

  snapshot->readers = std::move(replicating.empty() ? answering : replicating);
  snapshot->nodes.assign(entries_.begin(), entries_.end());
  snapshot_ = std::move(snapshot);
}

}  // namespace collector
