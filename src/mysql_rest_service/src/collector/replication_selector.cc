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
                                         const std::vector<Node> &read_only)
    : snapshot_{new_snapshot()} {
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
                                Clock::time_point) {
  if (auto *entry = find(node)) {
    const auto &status = std::get<ReplicationNodeStatus>(polled);
    entry->status = status;
    entry->position = mrs::database::to_position(status.position);
    entry->polled = true;
    entry->state = state_of(status);
    entry->server_read_only = status.read_only;
    choose();
  }
  return 1;
}

const ReplicationSelector::Entry *
ReplicationSelector::node_ahead_of_old_primary(const Entry &primary) const {
  if (primary.status->replicas > 0) return nullptr;
  for (const auto &other : entries_) {
    if (&other == &primary || !other.status || !other.status->reachable)
      continue;
    if (is_ahead(other.position, primary.position)) return &other;
  }
  return nullptr;
}

const ReplicationSelector::Entry *ReplicationSelector::choose_writer() const {
  const Entry *best = nullptr;
  for (const auto &e : entries_) {
    if (!e.for_writes || !e.is_primary() || node_ahead_of_old_primary(e))
      continue;
    // the most replicas, then the newest position, then the first
    const bool better = !best || e.status->replicas > best->status->replicas ||
                        (e.status->replicas == best->status->replicas &&
                         is_ahead(e.position, best->position) &&
                         !is_ahead(best->position, e.position));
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

void ReplicationSelector::choose() {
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
    if (!writer.is_primary() || has_rival) writer_.reset();
  }
  if (!writer_ && snapshot->complete) {
    if (const auto *writer = choose_writer()) writer_ = writer->node;
  }
  snapshot->writer = writer_;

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

    if (!e.reason.empty() || !e.for_reads || writer_ == e.node) continue;
    if (e.is_primary()) {
      // one that may take the writes is about to: the first round of polls
      // isn't over. One that the configuration gives no writes has the
      // newest data there is.
      if (!e.for_writes) replicating.push_back(e.node);
      continue;
    }
    (status.replicating ? replicating : answering).push_back(e.node);
  }
  log_writer_change(*snapshot_, snapshot->writer, snapshot->complete);

  snapshot->readers = std::move(replicating.empty() ? answering : replicating);
  snapshot->nodes.assign(entries_.begin(), entries_.end());
  snapshot_ = std::move(snapshot);
}

}  // namespace collector
