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

std::optional<DestinationGalera::Node> DestinationGalera::pick(
    const GaleraMonitor::Snapshot &snapshot) {
  if (role_ == Role::kReadOnly && !snapshot.readers.empty()) {
    const auto index = next_reader_.fetch_add(1, std::memory_order_relaxed) %
                       snapshot.readers.size();
    return snapshot.readers[index];
  }
  return snapshot.writer;
}

std::optional<DestinationGalera::Node> DestinationGalera::get_node(
    const WaitingOp wait) {
  auto snapshot = monitor_->snapshot();
  auto node = pick(*snapshot);
  if (node) return node;

  // there is a node for this role when there is a writer, or for reads a
  // reader; without waiting, the end of the first round of polls is enough
  if (wait == kNoWait && snapshot->complete) return {};
  const bool reads = role_ == Role::kReadOnly;
  const bool first_round_only = wait == kNoWait;
  snapshot = monitor_->wait_for([reads, first_round_only](const auto &s) {
    return s.writer.has_value() || (reads && !s.readers.empty()) ||
           (first_round_only && s.complete);
  });
  return pick(*snapshot);
}

bool DestinationGalera::is_node_supported(const Node &node) {
  const auto snapshot = monitor_->snapshot();
  if (role_ == Role::kReadOnly && !snapshot->readers.empty()) {
    return std::find(snapshot->readers.begin(), snapshot->readers.end(),
                     node) != snapshot->readers.end();
  }
  return snapshot->writer == node;
}

}  // namespace collector
