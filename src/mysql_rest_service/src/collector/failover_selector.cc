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

#include "collector/failover_selector.h"

#include <algorithm>

#ifdef RAPIDJSON_NO_SIZETYPEDEFINE
#include "my_rapidjson_size_t.h"
#endif

#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

namespace collector {

namespace {

// what a usable node is
const char *state(const FailoverNodeState &n) {
  if (n.status) return n.status->synced() ? "synced" : "desynced";
  if (!n.replication->is_replica())
    return n.replication->read_only ? "read-only" : "primary";
  return n.replication->replicating ? "replica" : "replica, not replicating";
}

}  // namespace

bool FailoverSnapshot::takes_reads(const Node &node) const {
  if (readers.empty()) return writer == node;
  return std::find(readers.begin(), readers.end(), node) != readers.end();
}

std::string FailoverSnapshot::to_json() const {
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> json{buffer};
  const auto string = [&json](const char *key, const std::string &value) {
    json.Key(key);
    json.String(value.c_str(), value.size());
  };

  json.StartObject();
  string("mode", mode);
  json.Key("writer");
  if (writer)
    json.String(writer->str().c_str());
  else
    json.Null();
  json.Key("nodes");
  json.StartArray();
  for (const auto &n : nodes) {
    const bool usable = n.polled() && n.reason.empty();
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
    string("state", !n.polled() ? "unknown" : !usable ? "unusable" : state(n));
    if (!n.reason.empty()) string("reason", n.reason);
    if (usable) {
      json.Key("serverReadOnly");
      json.Bool(n.status ? n.status->read_only : n.replication->read_only);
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

}  // namespace collector
