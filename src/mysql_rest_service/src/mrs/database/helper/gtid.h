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

#ifndef ROUTER_SRC_MYSQL_REST_SERVICE_SRC_MRS_DATABASE_HELPER_GTID_H_
#define ROUTER_SRC_MYSQL_REST_SERVICE_SRC_MRS_DATABASE_HELPER_GTID_H_

#include <charconv>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// restd: MariaDB's GTIDs. Upstream's classes were MySQL's (uuid:interval sets
// with ranges to merge); what the GtidManager asks of them is the same.

namespace mrs {
namespace database {

/// A GTID's domain: what the GtidManager keeps a position for.
using GTIDuuid = uint32_t;

/**
 * A MariaDB GTID: domain-server-sequence.
 *
 * Within a domain the sequence alone orders the transactions, whichever
 * server wrote them: after a promotion the new primary goes on with the next
 * one under its own server id.
 */
class Gtid {
 public:
  Gtid() = default;
  // not explicit: callers pass the text of a request or of the server
  Gtid(const std::string &text) { parse(text); }

  /// False, and not valid(), for anything but three numbers with '-' between.
  bool parse(std::string_view text) {
    *this = {};
    const auto number = [&text](auto *value, char end) {
      const auto *last = text.data() + text.size();
      const auto [next, error] = std::from_chars(text.data(), last, *value);
      if (error != std::errc{} || next == text.data()) return false;
      if (end ? (next == last || *next != end) : next != last) return false;
      text.remove_prefix(next - text.data() + (end ? 1 : 0));
      return true;
    };
    uint32_t domain, server;
    uint64_t sequence;
    if (!number(&domain, '-') || !number(&server, '-') || !number(&sequence, 0))
      return false;
    domain_ = domain;
    server_ = server;
    sequence_ = sequence;
    valid_ = true;
    return true;
  }

  bool valid() const { return valid_; }
  GTIDuuid get_uid() const { return domain_; }
  uint32_t server() const { return server_; }
  uint64_t sequence() const { return sequence_; }

  bool operator==(const Gtid &other) const {
    return valid_ == other.valid_ && domain_ == other.domain_ &&
           server_ == other.server_ && sequence_ == other.sequence_;
  }

  std::string to_string() const {
    if (!valid_) return {};
    return std::to_string(domain_) + "-" + std::to_string(server_) + "-" +
           std::to_string(sequence_);
  }

 private:
  bool valid_{false};
  uint32_t domain_{0};
  uint32_t server_{0};
  uint64_t sequence_{0};
};

/**
 * What a server has of one domain: every transaction up to a GTID, as an
 * entry of @@gtid_current_pos says it.
 */
class GtidSet {
 public:
  GtidSet() = default;
  GtidSet(const std::string &text) { parse(text); }

  bool parse(std::string_view text) { return last_.parse(text); }

  GTIDuuid get_uid() const { return last_.get_uid(); }

  /// The rule of MASTER_GTID_WAIT(). It takes a domain to have one history:
  /// gtid_strict_mode, or one server that writes. With two primaries a
  /// server at 0-2-8 need not have 0-1-7.
  bool contains(const Gtid &gtid) const {
    return last_.valid() && gtid.valid() && gtid.get_uid() == get_uid() &&
           gtid.sequence() <= last_.sequence();
  }

  /// Takes a GTID of this domain in; false for one of another domain.
  bool merge(const Gtid &gtid) {
    if (!gtid.valid() || (last_.valid() && gtid.get_uid() != get_uid()))
      return false;
    if (!last_.valid() || gtid.sequence() > last_.sequence()) last_ = gtid;
    return true;
  }

  /// the newest transaction of the domain
  const Gtid &last() const { return last_; }

  std::string to_string() const { return last_.to_string(); }

 private:
  Gtid last_;
};

/// A server's position: what it has of each domain.
using GtidSets = std::vector<GtidSet>;

inline bool contains(const GtidSets &position, const Gtid &gtid) {
  for (const auto &set : position)
    if (set.contains(gtid)) return true;
  return false;
}

/// A position as the server writes it: its GTIDs with ',' between.
inline GtidSets to_position(std::string_view text) {
  GtidSets result;
  while (!text.empty()) {
    const auto end = text.find(',');
    GtidSet set;
    if (set.parse(text.substr(0, end))) result.push_back(set);
    if (end == std::string_view::npos) break;
    text.remove_prefix(end + 1);
  }
  return result;
}

/// Whether `position` has a transaction that `other` hasn't.
inline bool is_ahead(const GtidSets &position, const GtidSets &other) {
  for (const auto &set : position)
    if (!contains(other, set.last())) return true;
  return false;
}

}  // namespace database
}  // namespace mrs

#endif  // ROUTER_SRC_MYSQL_REST_SERVICE_SRC_MRS_DATABASE_HELPER_GTID_H_
