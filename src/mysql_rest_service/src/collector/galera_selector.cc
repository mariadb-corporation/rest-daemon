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

#ifdef RAPIDJSON_NO_SIZETYPEDEFINE
#include "my_rapidjson_size_t.h"
#endif

#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include "mysql/harness/logging/logging.h"

IMPORT_LOG_FUNCTIONS()

namespace collector {

bool GaleraSelector::Snapshot::takes_reads(const Node &node) const {
  if (readers.empty()) return writer == node;
  return std::find(readers.begin(), readers.end(), node) != readers.end();
}

std::string GaleraSelector::Snapshot::to_json() const {
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> json{buffer};
  const auto string = [&json](const char *key, const std::string &value) {
    json.Key(key);
    json.String(value.c_str(), value.size());
  };

  json.StartObject();
  string("mode", "galera");
  json.Key("writer");
  if (writer)
    json.String(writer->str().c_str());
  else
    json.Null();
  json.Key("nodes");
  json.StartArray();
  for (const auto &n : nodes) {
    const bool usable = n.status && n.reason.empty();
    json.StartObject();
    string("address", n.node.str());
    // what the configuration lets the node do
    json.Key("readWrite");
    json.Bool(n.for_writes);
    json.Key("readOnly");
    json.Bool(n.for_reads);
    string("state", !n.status             ? "unknown"
                    : !usable             ? "unusable"
                    : !n.status->synced() ? "desynced"
                                          : "synced");
    if (!n.reason.empty()) string("reason", n.reason);
    if (usable) {
      json.Key("serverReadOnly");
      json.Bool(n.status->read_only);
    }
    // what the daemon sends to the node now
    json.Key("writes");
    json.Bool(writer == n.node);
    json.Key("reads");
    json.Bool(takes_reads(n.node));
    json.EndObject();
  }
  json.EndArray();
  json.EndObject();
  return buffer.GetString();
}

GaleraSelector::GaleraSelector(const std::vector<Node> &read_write,
                               const std::vector<Node> &read_only,
                               Clock::duration failback_delay)
    : failback_delay_{failback_delay} {
  const auto entry_of = [this](const Node &node) -> Entry & {
    auto it = std::find_if(entries_.begin(), entries_.end(),
                           [&](const Entry &e) { return e.node == node; });
    if (it != entries_.end()) return *it;
    return entries_.emplace_back(Entry{NodeState{node}});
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
  entry.status = status;
  entry.own_reason = status.unusable_reason();
  choose(now);
}

// The cluster the usable nodes belong to: the one most of them name; the
// first node's in a tie, so that every daemon decides the same.
std::string GaleraSelector::cluster_uuid() const {
  std::map<std::string, size_t> votes;
  for (const auto &e : entries_) {
    if (e.status && e.own_reason.empty()) ++votes[e.status->cluster_uuid];
  }
  std::string result;
  size_t most{0};
  for (const auto &e : entries_) {
    if (!e.status) continue;
    const auto it = votes.find(e.status->cluster_uuid);
    if (it != votes.end() && it->second > most) {
      most = it->second;
      result = it->first;
    }
  }
  return result;
}

std::optional<size_t> GaleraSelector::choose_writer(
    Clock::time_point now) const {
  if (writer_ && entries_[*writer_].writable_since) {
    // the writer is fine: only a node before it that has been back for long
    // enough takes over, so that a flapping node doesn't move the writes
    for (size_t i = 0; i < *writer_; ++i) {
      const auto &e = entries_[i];
      if (e.for_writes && e.writable_since &&
          now - *e.writable_since >= failback_delay_)
        return i;
    }
    return writer_;
  }

  // the first writable node, but none behind a node that wasn't polled yet:
  // at startup the answer of a later node must not come first
  for (size_t i = 0; i < entries_.size(); ++i) {
    const auto &e = entries_[i];
    if (!e.for_writes) continue;
    if (!e.status) break;
    if (e.writable_since) return i;
  }
  return {};
}

void GaleraSelector::log_node_change(Entry *entry) {
  // a node that doesn't answer is reported once, not for each of the errors
  // the attempts end with
  const std::string logged =
      entry->status->reachable ? entry->reason : "unreachable";
  if (logged == entry->logged_reason) return;

  if (entry->reason.empty()) {
    log_info("Failover: node %s is usable again", entry->node.str().c_str());
  } else {
    log_warning("Failover: node %s is not used: %s", entry->node.str().c_str(),
                entry->reason.c_str());
  }
  entry->logged_reason = logged;
}

void GaleraSelector::log_writer_change(std::optional<size_t> writer,
                                       bool complete) const {
  if (!writer) {
    // once, when the writer is lost or the first round of polls found none
    if (complete && (snapshot_->writer || !snapshot_->complete))
      log_error("Failover: no node can take writes");
  } else if (!writer_) {
    log_system("Failover: writes go to %s",
               entries_[*writer].node.str().c_str());
  } else if (writer != writer_) {
    log_system("Failover: writes move from %s to %s",
               entries_[*writer_].node.str().c_str(),
               entries_[*writer].node.str().c_str());
  }
}

void GaleraSelector::choose(Clock::time_point now) {
  const auto uuid = cluster_uuid();
  auto snapshot = std::make_shared<Snapshot>();
  snapshot->complete = true;

  std::vector<Node> synced_readers;
  std::vector<Node> donor_readers;
  for (auto &e : entries_) {
    if (!e.status) {
      snapshot->complete = false;
      continue;
    }
    e.reason = e.own_reason;
    if (e.reason.empty() && e.status->cluster_uuid != uuid)
      e.reason = "it belongs to another cluster (" + e.status->cluster_uuid +
                 ", the others: " + uuid + ")";
    log_node_change(&e);

    const bool usable = e.reason.empty();
    if (!usable || e.status->read_only) {
      e.writable_since.reset();
    } else if (!e.writable_since) {
      e.writable_since = now;
    }

    if (usable && e.for_reads)
      (e.status->synced() ? synced_readers : donor_readers).push_back(e.node);
  }

  const auto writer = choose_writer(now);
  log_writer_change(writer, snapshot->complete);
  writer_ = writer;
  if (writer_) snapshot->writer = entries_[*writer_].node;

  // A node that isn't Synced can be far behind, and a read that waits for
  // it to catch up (failover_sync_reads) can wait long: only when nothing
  // else is left. A Synced writer is something else: without readers the
  // reads go there.
  const bool synced_writer = writer_ && entries_[*writer_].status->synced();
  if (!synced_readers.empty())
    snapshot->readers = std::move(synced_readers);
  else if (!synced_writer)
    snapshot->readers = std::move(donor_readers);
  snapshot->nodes.assign(entries_.begin(), entries_.end());
  snapshot_ = std::move(snapshot);
}

}  // namespace collector
