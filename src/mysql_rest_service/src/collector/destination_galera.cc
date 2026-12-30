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

#include "collector/destination_galera.h"

#include <algorithm>

namespace collector {

std::vector<DestinationGalera::Node> DestinationGalera::candidates(
    const GaleraMonitor::Snapshot &snapshot) const {
  if (role_ == Role::kReadOnly && !snapshot.readers.empty())
    return snapshot.readers;
  if (snapshot.writer) return {*snapshot.writer};
  return {};
}

std::optional<DestinationGalera::Node> DestinationGalera::pick(
    const GaleraMonitor::Snapshot &snapshot) {
  const auto nodes = candidates(snapshot);
  if (nodes.empty()) return {};
  if (nodes.size() == 1) return nodes.front();
  return nodes[next_reader_.fetch_add(1, std::memory_order_relaxed) %
               nodes.size()];
}

std::optional<DestinationGalera::Node> DestinationGalera::get_node(
    const WaitingOp wait) {
  if (wait == kNoWait) return pick(*monitor_->snapshot());
  return pick(*monitor_->wait_for(
      [this](const auto &snapshot) { return !candidates(snapshot).empty(); }));
}

bool DestinationGalera::is_node_supported(const Node &node) {
  // as candidates(), without the copy: this runs for every request
  const auto snapshot = monitor_->snapshot();
  const auto &readers = snapshot->readers;
  if (role_ == Role::kReadOnly && !readers.empty())
    return std::find(readers.begin(), readers.end(), node) != readers.end();
  return snapshot->writer == node;
}

}  // namespace collector
