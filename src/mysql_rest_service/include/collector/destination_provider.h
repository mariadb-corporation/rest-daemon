/*
  Copyright (c) 2023, 2026, Oracle and/or its affiliates.
  Copyright (c) 2026, MariaDB plc.

  This program is free software; you can redistribute it and/or modify
  it under the terms of the GNU General Public License, version 2.0,
  as published by the Free Software Foundation.

  This program is designed to work with certain software (including
  but not limited to OpenSSL) that is licensed under separate terms,
  as designated in a particular file or component or in included license
  documentation.  The authors of MySQL and, with respect to its
  modifications and additions, MariaDB plc hereby grant you an additional
  permission to link the program and your derivative works with the
  separately licensed software that they have either included with
  the program or referenced in the documentation.

  This program is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with this program; if not, write to the Free Software
  Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
*/

#ifndef ROUTER_SRC_MYSQL_REST_SERVICE_INCLUDE_COLLECTOR_DESTINATION_PROVIDER_H_
#define ROUTER_SRC_MYSQL_REST_SERVICE_INCLUDE_COLLECTOR_DESTINATION_PROVIDER_H_

#include <optional>
#include <stdexcept>
#include <vector>

#include "mrs/interface/ssl_configuration.h"
#include "mysql/harness/destination.h"

namespace collector {

/// No node can take the connection right now (answered with a 503).
class NoDestinationError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

/// the port of a MariaDB server whose address names none
inline constexpr uint16_t kDefaultServerPort{3306};

class DestinationProvider {
 public:
  using Node = mysql_harness::Destination;
  using SslConfiguration = mrs::SslConfiguration;

  /// kNoWait: the node to use by what is known. A provider that follows a
  /// cluster still waits for what it is about to know (DestinationFailover).
  /// kWaitUntilAvaiable: waits for a node to be usable, for a limited time.
  enum WaitingOp { kNoWait, kWaitUntilAvaiable, kWaitUntilTimeout };

 public:
  virtual ~DestinationProvider() = default;

  virtual std::optional<Node> get_node(const WaitingOp) = 0;
  /// get_node(), or NoDestinationError when there is none.
  Node require_node(const WaitingOp wait) {
    auto node = get_node(wait);
    if (!node) throw NoDestinationError("No MariaDB node is available.");
    return *node;
  }
  virtual bool is_node_supported(const Node &node) = 0;
  virtual const SslConfiguration &get_ssl_configuration() = 0;
  virtual bool is_dynamic() const = 0;
  /// A connection to the node failed in a way that puts the node in doubt
  /// (is_node_failure()); a provider that follows the nodes looks at it now.
  virtual void report_failure(const Node &) {}
  /// Returns when the provider has looked at the node for writes, if that
  /// was reported: the next node it gives out for writes is chosen with that
  /// known.
  virtual void wait_for_reported() {}
};

}  // namespace collector

#endif  // ROUTER_SRC_MYSQL_REST_SERVICE_INCLUDE_COLLECTOR_DESTINATION_PROVIDER_H_
