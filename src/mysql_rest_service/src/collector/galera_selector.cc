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
#include <optional>
#include <utility>

#ifdef RAPIDJSON_NO_SIZETYPEDEFINE
#include "my_rapidjson_size_t.h"
#endif

#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include "collector/destination_provider.h"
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
    // not configured: from the cluster's member list
    if (n.discovered) {
      json.Key("discovered");
      json.Bool(true);
    }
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
                               Clock::duration failback_delay,
                               bool discover_nodes)
    : failback_delay_{failback_delay},
      discover_nodes_{discover_nodes},
      has_readers_{!read_only.empty()} {
  const auto entry_of = [this](const Node &node) -> Entry & {
    if (const auto index = index_of(node)) return entries_[*index];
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

std::optional<size_t> GaleraSelector::index_of(const Node &node) const {
  for (size_t i = 0; i < entries_.size(); ++i)
    if (entries_[i].node == node) return i;
  return {};
}

int GaleraSelector::update(const Node &node, const GaleraNodeStatus &status,
                           Clock::time_point now) {
  auto index = index_of(node);
  if (!index) return 1;
  entries_[*index].status = status;
  entries_[*index].own_reason = status.unusable_reason();
  choose(now, node);

  // the discovered nodes may have changed
  index = index_of(node);
  const bool unusable_member =
      index && entries_[*index].discovered && !entries_[*index].reason.empty();
  return unusable_member ? kUnusableMemberIntervals : 1;
}

namespace {

// A member as the node `reporter` lists it. A node that doesn't know its
// port lists 0: the cluster's nodes usually share one, so the reporter's.
std::optional<GaleraSelector::Node> member_node(
    const std::string &address, const GaleraSelector::Node &reporter) {
  // a node that couldn't work out its address lists the setting's value
  if (address == "AUTO") return {};
  auto tcp = mysql_harness::make_tcp_destination(address);
  if (!tcp || tcp->hostname().empty()) return {};
  if (tcp->port() == 0)
    tcp->port(reporter.is_tcp() ? reporter.as_tcp().port()
                                : kDefaultServerPort);
  return GaleraSelector::Node{std::move(*tcp)};
}

}  // namespace

void GaleraSelector::discover(const std::string &cluster_uuid) {
  // by address: the same order on every daemon
  std::map<std::string, Node> members;
  bool listed = false;
  for (const auto &e : entries_) {
    if (!e.status || !e.own_reason.empty() ||
        e.status->cluster_uuid != cluster_uuid)
      continue;
    // a member that isn't used is polled rarely: its list is old, and keeps
    // the members that left
    if (e.discovered && !e.reason.empty()) continue;
    listed = true;
    for (const auto &address : e.status->members) {
      if (const auto node = member_node(address, e.node))
        members.emplace(node->str(), *node);
    }
  }
  // no usable node, no list: what is known stays
  if (!listed) return;

  std::erase_if(entries_, [&members](const Entry &e) {
    if (!e.discovered || members.contains(e.node.str())) return false;
    log_info("Failover: node %s left the cluster's member list",
             e.node.str().c_str());
    return true;
  });
  for (const auto &e : entries_) members.erase(e.node.str());
  for (const auto &[address, node] : members) {
    log_info("Failover: found node %s in the cluster's member list",
             address.c_str());
    Entry entry{NodeState{node}};
    entry.discovered = true;
    entry.for_writes = true;
    entry.for_reads = has_readers_;
    entry.logged_reason.reset();
    // after the configured nodes, sorted among the discovered ones
    const auto before = std::find_if(
        entries_.begin(), entries_.end(), [&address](const Entry &e) {
          return e.discovered && e.node.str() > address;
        });
    entries_.insert(before, std::move(entry));
  }
}

const GaleraSelector::Entry *GaleraSelector::alias_of(
    const Entry &entry) const {
  if (!entry.status || entry.status->node_uuid.empty()) return nullptr;
  for (const auto &other : entries_) {
    if (&other == &entry) break;
    if (other.status && other.status->node_uuid == entry.status->node_uuid)
      return &other;
  }
  return nullptr;
}

// The cluster the usable nodes belong to: the one most of them name; the
// first node's in a tie, so that every daemon decides the same. The
// configured nodes decide: which members were found depends on the order of
// the polls. The members only when no configured node is usable.
std::string GaleraSelector::cluster_uuid() const {
  std::map<std::string, size_t> votes;
  for (const bool discovered : {false, true}) {
    for (const auto &e : entries_) {
      // a node under two addresses has one vote
      if (e.discovered == discovered && e.status && e.own_reason.empty() &&
          !alias_of(e))
        ++votes[e.status->cluster_uuid];
    }
    if (!votes.empty()) break;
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
  const auto current = writer_ ? index_of(*writer_) : std::nullopt;
  if (current && entries_[*current].writable_since) {
    // the writer is fine: only a node before it that has been back for long
    // enough takes over, so that a flapping node doesn't move the writes
    for (size_t i = 0; i < *current; ++i) {
      const auto &e = entries_[i];
      if (e.for_writes && e.writable_since &&
          now - *e.writable_since >= failback_delay_)
        return i;
    }
    return current;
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
    log_info("Failover: node %s is usable%s", entry->node.str().c_str(),
             entry->logged_reason ? " again" : "");
  } else if (entry->discovered) {
    // nothing to act on: a member's address may not be one the daemon can
    // reach, or be a second one of a node it already knows
    log_info("Failover: node %s of the member list is not used: %s",
             entry->node.str().c_str(), entry->reason.c_str());
  } else {
    log_warning("Failover: node %s is not used: %s", entry->node.str().c_str(),
                entry->reason.c_str());
  }
  entry->logged_reason = logged;
}

void GaleraSelector::log_writer_change(const std::optional<Node> &writer,
                                       bool complete) const {
  if (!writer) {
    // once, when the writer is lost or the first round of polls found none
    if (complete && (snapshot_->writer || !snapshot_->complete))
      log_error("Failover: no node can take writes");
  } else if (!writer_) {
    log_system("Failover: writes go to %s", writer->str().c_str());
  } else if (writer != writer_) {
    log_system("Failover: writes move from %s to %s", writer_->str().c_str(),
               writer->str().c_str());
  }
}

void GaleraSelector::choose(Clock::time_point now, const Node &polled) {
  const auto uuid = cluster_uuid();
  if (discover_nodes_) discover(uuid);
  auto snapshot = std::make_shared<Snapshot>();
  snapshot->complete = true;

  std::vector<Node> synced_readers;
  std::vector<Node> donor_readers;
  for (auto &e : entries_) {
    if (!e.status) {
      snapshot->complete = false;
      continue;
    }
    std::string previous = std::move(e.reason);
    e.reason = e.own_reason;
    if (e.reason.empty() && e.status->cluster_uuid != uuid)
      e.reason = "it belongs to another cluster (" + e.status->cluster_uuid +
                 ", the others: " + uuid + ")";
    // One node under two addresses is used once, under the first of them:
    // a member that advertises another address than the configured one, or
    // a node configured by its name and by its IP. A configured address
    // stays in use for what the first one isn't configured for: the name
    // in the read-write list and the IP in the read-only one.
    const auto *same = e.reason.empty() ? alias_of(e) : nullptr;
    if (same && !e.discovered &&
        ((e.for_writes && !same->for_writes) ||
         (e.for_reads && !same->for_reads)))
      same = nullptr;
    if (same) {
      e.reason = "it is the node " + same->node.str() +
                 (e.discovered ? ", under the address it advertises"
                               : ", configured under a second address");
    }
    // A member that wasn't used is polled rarely, and this isn't its poll:
    // its status may be old, of a node that is gone meanwhile. It stays as
    // it was until its own poll, which take_rechecks() asks for.
    if (e.discovered && e.reason.empty() && !previous.empty() &&
        !(e.node == polled)) {
      e.reason = std::move(previous);
      if (std::find(recheck_.begin(), recheck_.end(), e.node) == recheck_.end())
        recheck_.push_back(e.node);
    }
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
  if (writer) snapshot->writer = entries_[*writer].node;
  log_writer_change(snapshot->writer, snapshot->complete);
  writer_ = snapshot->writer;

  // A node that isn't Synced can be far behind, and a read that waits for
  // it to catch up (failover_sync_reads) can wait long: only when nothing
  // else is left. A Synced writer is something else: without readers the
  // reads go there.
  const bool synced_writer = writer && entries_[*writer].status->synced();
  if (!synced_readers.empty())
    snapshot->readers = std::move(synced_readers);
  else if (!synced_writer)
    snapshot->readers = std::move(donor_readers);
  snapshot->nodes.assign(entries_.begin(), entries_.end());
  snapshot_ = std::move(snapshot);
}

}  // namespace collector
