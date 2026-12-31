/*
  Copyright (c) 2024, 2026, Oracle and/or its affiliates.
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

#include "mrs/monitored/gtid_functions.h"

#include <string>
#include <vector>

#include "mrs/router_observation_entities.h"

#include "helper/json/rapid_json_to_text.h"
#include "mysql/harness/logging/logging.h"

IMPORT_LOG_FUNCTIONS()

namespace mrs {
namespace monitored {

namespace {

std::string remembered(collector::CountedMySQLSession *session,
                       mrs::GtidManager *gtid_manager, std::string gtid) {
  if (gtid.empty()) return gtid;
  Counter<kEntityCounterRestMetadataGtids>::increment();
  gtid_manager->remember(
      session->get_connection_parameters().conn_opts.destination, {gtid});
  return gtid;
}

}  // namespace

std::string get_session_tracked_gtids_for_metadata_response(
    collector::CountedMySQLSession *session, mrs::GtidManager *gtid_manager) {
  // restd: MariaDB tracks @@last_gtid as a system variable: its name, then
  // its value, in what the last answer of the server reported as changed.
  // Nothing on a server without a binary log: the answer carries no GTID.
  const auto tracked =
      session->get_session_tracker_data(SESSION_TRACK_SYSTEM_VARIABLES);
  for (size_t i = 0; i + 1 < tracked.size(); i += 2) {
    if (tracked[i] == "last_gtid")
      return remembered(session, gtid_manager, tracked[i + 1]);
  }

  return {};
}

std::string get_last_gtid_for_metadata_response(
    collector::CountedMySQLSession *session, mrs::GtidManager *gtid_manager) {
  auto row = session->query_one("SELECT @@last_gtid");
  if (!row || !row->size() || !(*row)[0]) return {};
  return remembered(session, gtid_manager, (*row)[0]);
}

}  // namespace monitored
}  // namespace mrs
