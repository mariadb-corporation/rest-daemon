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

#include "collector/destination_failover.h"

#include <algorithm>

namespace collector {

std::vector<DestinationFailover::Node> DestinationFailover::candidates(
    const FailoverMonitor::Snapshot &snapshot) const {
  if (role_ == Role::kReadOnly && !snapshot.readers.empty())
    return snapshot.readers;
  if (snapshot.writer) return {*snapshot.writer};
  return {};
}

std::optional<DestinationFailover::Node> DestinationFailover::pick(
    const FailoverMonitor::Snapshot &snapshot) {
  const auto nodes = candidates(snapshot);
  if (nodes.empty()) return {};
  if (nodes.size() == 1) return nodes.front();
  return nodes[next_reader_.fetch_add(1, std::memory_order_relaxed) %
               nodes.size()];
}

bool DestinationFailover::has_candidates(
    const FailoverMonitor::Snapshot &snapshot) const {
  return snapshot.writer.has_value() ||
         (role_ == Role::kReadOnly && !snapshot.readers.empty());
}

std::optional<DestinationFailover::Node> DestinationFailover::get_node(
    const WaitingOp wait) {
  // kNoWait doesn't wait for a node to become usable, but it does for the
  // first answer of a node that wasn't polled yet, which may be the one to
  // use: the daemon has just started, or the node was found in the member
  // list a moment ago. That answer comes within the check timeout, as a
  // rule. Once every node has answered and none can be used, waiting
  // doesn't help: the request fails at once. Unless the writer was made
  // read-only a moment ago: that is how a promotion begins, and the new
  // primary is there before a client could send the request again. Either
  // wait ends after the monitor's max_wait().
  return pick(*monitor_->wait_for([this, wait](const auto &snapshot) {
    return has_candidates(snapshot) ||
           (wait == kNoWait && snapshot.complete && !snapshot.awaiting_writer);
  }));
}

bool DestinationFailover::is_node_supported(const Node &node) {
  // as candidates(), without the copy: this runs for every request
  const auto snapshot = monitor_->snapshot();
  return role_ == Role::kReadOnly ? snapshot->takes_reads(node)
                                  : snapshot->writer == node;
}

}  // namespace collector
