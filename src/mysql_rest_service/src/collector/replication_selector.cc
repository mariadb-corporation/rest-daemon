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

#include "mrs/database/helper/gtid.h"
#include "mysql/harness/logging/logging.h"

IMPORT_LOG_FUNCTIONS()

namespace collector {

namespace {

using mrs::database::is_ahead;
using mrs::database::to_position;

std::shared_ptr<FailoverSnapshot> new_snapshot() {
  auto snapshot = std::make_shared<FailoverSnapshot>();
  snapshot->mode = "replication";
  return snapshot;
}

}  // namespace

ReplicationSelector::ReplicationSelector(const std::vector<Node> &read_write,
                                         const std::vector<Node> &read_only)
    : snapshot_{new_snapshot()} {
  const auto entry_of = [this](const Node &node) -> Entry & {
    for (auto &e : entries_)
      if (e.node == node) return e;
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

int ReplicationSelector::update(const Node &node,
                                const FailoverNodeStatus &status,
                                Clock::time_point) {
  for (auto &e : entries_) {
    if (!(e.node == node)) continue;
    e.replication = std::get<ReplicationNodeStatus>(status);
    choose();
    break;
  }
  return 1;
}

const ReplicationSelector::Entry *ReplicationSelector::node_ahead_of(
    const Entry &entry) const {
  const auto position = to_position(entry.replication->position);
  for (const auto &other : entries_) {
    if (&other == &entry || !other.replication || !other.replication->reachable)
      continue;
    if (is_ahead(to_position(other.replication->position), position))
      return &other;
  }
  return nullptr;
}

const ReplicationSelector::Entry *ReplicationSelector::choose_writer() const {
  const Entry *best = nullptr;
  for (const auto &e : entries_) {
    if (!e.for_writes || !e.replication || !e.replication->is_primary())
      continue;
    // an old primary that came back while the primary is away
    if (e.replication->replicas == 0 && node_ahead_of(e)) continue;
    if (!best) {
      best = &e;
      continue;
    }
    const auto &b = *best->replication;
    const bool newer = is_ahead(to_position(e.replication->position),
                                to_position(b.position)) &&
                       !is_ahead(to_position(b.position),
                                 to_position(e.replication->position));
    if (e.replication->replicas > b.replicas ||
        (e.replication->replicas == b.replicas && newer))
      best = &e;
  }
  return best;
}

void ReplicationSelector::log_node_change(Entry *entry) {
  // a node that doesn't answer is reported once, not for each of the errors
  // the attempts end with
  const std::string logged =
      entry->replication->reachable ? entry->reason : "unreachable";
  if (logged == entry->logged_reason) return;

  if (entry->reason.empty()) {
    log_info("Failover: node %s is usable again", entry->node.str().c_str());
  } else if (entry->replication->is_primary()) {
    // a second primary: writes that go there are lost to the others
    log_error("Failover: node %s is not used: %s", entry->node.str().c_str(),
              entry->reason.c_str());
  } else {
    log_warning("Failover: node %s is not used: %s", entry->node.str().c_str(),
                entry->reason.c_str());
  }
  entry->logged_reason = logged;
}

void ReplicationSelector::log_writer_change(const std::optional<Node> &writer,
                                            bool complete) const {
  if (!writer) {
    // once, when the writer is lost or the first round of polls found none
    if (complete && (snapshot_->writer || !snapshot_->complete))
      log_error("Failover: no node can take writes");
  } else if (!snapshot_->writer) {
    log_system("Failover: writes go to %s", writer->str().c_str());
  } else if (writer != snapshot_->writer) {
    log_system("Failover: writes move from %s to %s",
               snapshot_->writer->str().c_str(), writer->str().c_str());
  }
}

void ReplicationSelector::choose() {
  auto snapshot = new_snapshot();
  snapshot->complete =
      std::all_of(entries_.begin(), entries_.end(),
                  [](const Entry &e) { return e.replication.has_value(); });

  const auto entry_of = [this](const Node &node) -> const Entry & {
    return *std::find_if(entries_.begin(), entries_.end(),
                         [&node](const Entry &e) { return e.node == node; });
  };
  // The writer stays while it is a primary. A new one is chosen once every
  // node has answered or failed to: the first primary to answer may be an
  // old one.
  if (writer_ && !entry_of(*writer_).replication->is_primary()) writer_.reset();
  if (!writer_ && snapshot->complete) {
    if (const auto *writer = choose_writer()) writer_ = writer->node;
  }
  snapshot->writer = writer_;

  std::vector<Node> replicating;
  std::vector<Node> answering;
  for (auto &e : entries_) {
    if (!e.replication) continue;
    const auto &status = *e.replication;
    e.reason.clear();
    if (!status.reachable) {
      e.reason = status.error.empty() ? "it doesn't answer" : status.error;
    } else if (status.is_primary() && !(writer_ == e.node)) {
      if (writer_) {
        e.reason =
            "it is a second primary (not read-only, and it replicates "
            "from nobody): the writes go to " +
            writer_->str();
      } else if (const auto *ahead =
                     e.for_writes ? node_ahead_of(e) : nullptr) {
        e.reason = "it is not read-only, but no node replicates from it and " +
                   ahead->node.str() + " has transactions it lacks";
      }
    }
    log_node_change(&e);

    if (!e.reason.empty() || !e.for_reads || writer_ == e.node) continue;
    if (status.is_primary()) {
      // one that may take the writes is about to: the first round of polls
      // isn't over. One that the configuration gives no writes has the
      // newest data there is.
      if (!e.for_writes) replicating.push_back(e.node);
      continue;
    }
    (status.replicating ? replicating : answering).push_back(e.node);
  }
  log_writer_change(snapshot->writer, snapshot->complete);

  snapshot->readers = std::move(replicating.empty() ? answering : replicating);
  snapshot->nodes.assign(entries_.begin(), entries_.end());
  snapshot_ = std::move(snapshot);
}

}  // namespace collector
