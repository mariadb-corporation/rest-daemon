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

#include "collector/galera_selector.h"

#include <algorithm>
#include <map>

#include "mysql/harness/logging/logging.h"

IMPORT_LOG_FUNCTIONS()

namespace collector {

std::string GaleraNodeStatus::unusable_reason() const {
  if (!reachable) return error.empty() ? "it doesn't answer" : error;
  if (!is_galera) return "it is not a Galera node";
  if (cluster_status != "Primary")
    return "it is outside the primary component (wsrep_cluster_status: " +
           cluster_status + ")";
  if (!ready) return "wsrep_ready is OFF";
  if (local_state != kStateSynced && local_state != kStateDonor)
    return "it is not synced (wsrep_local_state: " +
           std::to_string(local_state) + ")";
  if (reject_queries != "NONE")
    return "wsrep_reject_queries is " + reject_queries;
  return {};
}

GaleraSelector::GaleraSelector(const std::vector<Node> &read_write,
                               const std::vector<Node> &read_only,
                               Clock::duration failback_delay)
    : failback_delay_{failback_delay} {
  const auto entry_of = [this](const Node &node) -> Entry & {
    auto it = std::find_if(entries_.begin(), entries_.end(),
                           [&](const Entry &e) { return e.node == node; });
    if (it != entries_.end()) return *it;
    return entries_.emplace_back(Entry{node});
  };
  for (const auto &node : read_write) entry_of(node).for_writes = true;
  for (const auto &node : read_only) entry_of(node).for_reads = true;
}

std::vector<GaleraSelector::Node> GaleraSelector::nodes() const {
  std::vector<Node> result;
  for (const auto &e : entries_) result.push_back(e.node);
  return result;
}

void GaleraSelector::update(size_t index, const GaleraNodeStatus &status,
                            Clock::time_point now) {
  auto &entry = entries_.at(index);
  entry.polled = true;
  entry.status = status;
  choose(now);
}

// The cluster the usable nodes belong to: the one most of them name; the
// first node's in a tie, so that every daemon decides the same.
std::string GaleraSelector::cluster_uuid() const {
  std::map<std::string, size_t> votes;
  for (const auto &e : entries_) {
    if (e.polled && e.status.unusable_reason().empty())
      ++votes[e.status.cluster_uuid];
  }
  std::string result;
  size_t most{0};
  for (const auto &e : entries_) {
    const auto it = votes.find(e.status.cluster_uuid);
    if (!e.polled || it == votes.end()) continue;
    if (it->second > most) {
      most = it->second;
      result = it->first;
    }
  }
  return result;
}

std::optional<size_t> GaleraSelector::choose_writer(
    Clock::time_point now) const {
  // the first writable node, but none behind a node that wasn't polled yet:
  // at startup the answer of a later node must not come first
  std::optional<size_t> first;
  for (size_t i = 0; i < entries_.size() && !first; ++i) {
    const auto &e = entries_[i];
    if (!e.for_writes) continue;
    if (!e.polled) break;
    if (e.writable) first = i;
  }

  if (!writer_ || !entries_[*writer_].writable) return first;

  // the writer is fine: only a node before it that has been back for long
  // enough takes over, so that a flapping node doesn't move the writes
  for (size_t i = 0; i < *writer_; ++i) {
    const auto &e = entries_[i];
    if (e.for_writes && e.writable &&
        now - e.writable_since >= failback_delay_)
      return i;
  }
  return writer_;
}

void GaleraSelector::choose(Clock::time_point now) {
  const auto uuid = cluster_uuid();
  auto snapshot = std::make_shared<Snapshot>();
  snapshot->complete = true;

  std::vector<Node> synced_readers;
  std::vector<Node> donor_readers;
  for (auto &e : entries_) {
    if (!e.polled) {
      snapshot->complete = false;
      continue;
    }
    auto reason = e.status.unusable_reason();
    if (reason.empty() && e.status.cluster_uuid != uuid)
      reason = "it belongs to another cluster (" + e.status.cluster_uuid +
               ", the others: " + uuid + ")";

    // a node that doesn't answer is reported once, not for each of the
    // errors the attempts end with
    const std::string logged = e.status.reachable ? reason : "unreachable";
    if (logged != e.logged_reason) {
      if (reason.empty()) {
        log_info("Failover: node %s is usable again", e.node.str().c_str());
      } else {
        log_warning("Failover: node %s is not used: %s", e.node.str().c_str(),
                    reason.c_str());
      }
      e.logged_reason = logged;
    }

    const bool usable = reason.empty();
    const bool writable = usable && !e.status.read_only;
    if (writable && !e.writable) e.writable_since = now;
    e.writable = writable;

    if (usable && e.for_reads)
      (e.status.synced() ? synced_readers : donor_readers).push_back(e.node);
  }

  const auto writer = choose_writer(now);
  if (!writer && snapshot->complete && !no_writer_logged_) {
    log_error("Failover: no node can take writes");
    no_writer_logged_ = true;
  }
  if (writer != writer_) {
    if (!writer) {
      // reported above, once every node has been polled
    } else if (!writer_) {
      log_system("Failover: writes go to %s",
                 entries_[*writer].node.str().c_str());
    } else {
      log_system("Failover: writes move from %s to %s",
                 entries_[*writer_].node.str().c_str(),
                 entries_[*writer].node.str().c_str());
    }
    writer_ = writer;
    if (writer_) no_writer_logged_ = false;
  }
  if (writer_) snapshot->writer = entries_[*writer_].node;

  // a node that isn't Synced can be far behind: only when nothing else is left
  snapshot->readers =
      synced_readers.empty() ? std::move(donor_readers)
                             : std::move(synced_readers);
  snapshot_ = std::move(snapshot);
}

}  // namespace collector
