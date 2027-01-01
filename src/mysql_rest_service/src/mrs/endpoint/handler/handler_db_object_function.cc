/*
 Copyright (c) 2021, 2026, Oracle and/or its affiliates.
 Copyright (c) 2026, 2027, MariaDB plc.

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

#include "mrs/endpoint/handler/handler_db_object_function.h"

#include <string>

#include "helper/json/text_to.h"
#include "helper/json/jvalue.h"
#include "helper/json/to_string.h"
#include "helper/media_detector.h"
#include "helper/sqlstring_utils.h"
#include "mrs/database/helper/sp_function_query.h"
#include "mrs/database/query_rest_function.h"
#include "mrs/endpoint/handler/helper/utilities.h"
#include "mrs/endpoint/handler/routine_utilities.h"
#include "mrs/http/error.h"
#include "mrs/monitored/gtid_functions.h"
#include "mrs/rest/request_context.h"
#include "mrs/router_observation_entities.h"

#include "mysql/harness/logging/logging.h"
#include "mysql/harness/utility/container/generic.h"

IMPORT_LOG_FUNCTIONS()

namespace mrs {
namespace endpoint {
namespace handler {

using HttpResult = mrs::rest::Handler::HttpResult;
using CachedObject = collector::MysqlCacheManager::CachedObject;
using Url = helper::http::Url;
using Authorization = mrs::rest::Handler::Authorization;

// static std::string to_string(
//    const std::string &value,
//    mrs::database::entry::Parameter::ParameterDataType dt) {
//  switch (dt) {
//    case mrs::database::entry::Parameter::parameterString: {
//      rapidjson::Document d;
//      d.SetString(value.c_str(), value.length());
//      return helper::json::to_string(&d);
//    }
//    case mrs::database::entry::Parameter::parameterInt:
//      return value;
//    case mrs::database::entry::Parameter::parameterDouble:
//      return value;
//    case mrs::database::entry::Parameter::parameterBoolean:
//      return value;
//    case mrs::database::entry::Parameter::parameterLong:
//      return value;
//    case mrs::database::entry::Parameter::parameterTimestamp: {
//      rapidjson::Document d;
//      d.SetString(value.c_str(), value.length());
//      return helper::json::to_string(&d);
//    }
//    default:
//      return "";
//  }
//
//  return "";
//}

HandlerDbObjectFunction::HandlerDbObjectFunction(
    std::weak_ptr<DbObjectEndpoint> endpoint,
    mrs::interface::AuthorizeManager *auth_manager,
    mrs::GtidManager *gtid_manager, collector::MysqlCacheManager *cache,
    mrs::ResponseCache *response_cache,
    mrs::database::SlowQueryMonitor *slow_monitor)
    : HandlerDbObjectTable{endpoint, auth_manager,   gtid_manager,
                           cache,    response_cache, slow_monitor} {}

HttpResult HandlerDbObjectFunction::handle_put(rest::RequestContext *ctxt) {
  auto &input_buffer = ctxt->request->get_input_buffer();
  auto size = input_buffer.length();
  auto request_body = input_buffer.pop_front(size);

  return handle_post(ctxt, request_body);
}

HttpResult HandlerDbObjectFunction::handle_post(
    rest::RequestContext *ctxt, const std::vector<uint8_t> &document) {
  using namespace std::string_literals;

  rapidjson::Document doc;
  // restd: refuses too deep a document (helper::json::k_max_nesting_depth)
  helper::json::text_to(&doc, document);

  if (!doc.IsObject())
    throw std::invalid_argument(
        "Parameters must be encoded as fields in Json object.");

  auto &rs = entry_->fields;

  check_input_parameters(rs.parameters.fields, doc);

  return call(ctxt, std::move(doc));
}

HttpResult HandlerDbObjectFunction::call(
    rest::RequestContext *ctxt, const helper::http::Url::Parameters &query_kv) {
  using namespace std::string_literals;

  Url::Keys keys;
  Url::Values values;

  auto obj = entry_->object_description;
  auto user_id = get_user_id(ctxt, false);

  auto sql_values = database::create_function_argument_list(
      obj.get(), query_kv, ownership_, user_id);
  auto session = get_session(ctxt, collector::kMySQLConnectionUserdataRW);
  // Stored procedures may change the state of the SQL session,
  // we need ensure that its going to be reset.
  // Set as dirty, directly before executing queries.
  session.set_dirty();

  assert(entry_->format != mrs::database::entry::DbObject::formatFeed &&
         "Functions may generate only single value results, thus feed is not "
         "acceptable.");
  database::QueryRestFunction db;
  try {
    if (entry_->format != mrs::database::entry::DbObject::formatMedia) {
      log_debug(
          "HandlerDbObjectFunction::handle_get - generating 'Item' response");

      slow_monitor_->execute(
          [&]() { db.query_entries(session.get(), obj, sql_values); },
          session.get(), get_options().query.timeout);

      Counter<kEntityCounterRestReturnedItems>::increment(db.items);
      Counter<kEntityCounterRestAffectedItems>::increment(
          session->affected_rows());

      database::QueryRestFunction::CustomMetadata custom_metadata;
      if (get_options().metadata.gtid && gtid_manager_) {
        auto gtid = mrs::monitored::get_last_gtid_for_metadata_response(
            session.get(), gtid_manager_);
        if (!gtid.empty()) {
          custom_metadata["gtid"] = gtid;
        }
      }
      db.serialize_response(custom_metadata);

      return {std::move(db.response)};
    }
    slow_monitor_->execute(
        [&]() { db.query_raw(session.get(), obj, sql_values); }, session.get(),
        get_options().query.timeout);

    log_debug("media has size:%i", (int)db.response.length());

    Counter<kEntityCounterRestReturnedItems>::increment(db.items);
    Counter<kEntityCounterRestAffectedItems>::increment(
        session->affected_rows());
  } catch (const mysqlrouter::MySQLSession::Error &e) {
    return handler_mysqlerror(e, db.get_sql_state());
  }

  if (entry_->autodetect_media_type) {
    log_debug("HandlerDbObjectFunction::handle_get - autodetection response");
    helper::MediaDetector md;
    auto detected_type = md.detect(db.response);

    return {std::move(db.response), detected_type};
  }

  if (entry_->media_type.has_value()) {
    return {std::move(db.response), entry_->media_type.value()};
  }

  return {std::move(db.response), helper::MediaType::typeUnknownBinary};
}

HttpResult HandlerDbObjectFunction::call(rest::RequestContext *ctxt,
                                         rapidjson::Document doc) {
  auto session = get_session(ctxt, collector::kMySQLConnectionUserdataRW);

  auto obj = entry_->object_description;
  auto user_id = get_user_id(ctxt, false);

  auto values = database::create_function_argument_list(obj.get(), doc,
                                                        ownership_, user_id);

  // Stored procedures may change the state of the SQL session,
  // we need ensure that its going to be reset.
  // Set as dirty, directly before executing queries.
  session.set_dirty();

  log_debug("HandlerDbObjectFunction::handle_put start format=%i",
            (int)entry_->format);

  database::QueryRestFunction db;
  try {
    if (entry_->format != mrs::database::entry::DbObject::formatMedia) {
      slow_monitor_->execute(
          [&]() { db.query_entries(session.get(), obj, values); },
          session.get(), get_options().query.timeout);

      database::QueryRestFunction::CustomMetadata custom_metadata;
      // restd: also for the session, whose reads wait for what it wrote
      if ((get_options().metadata.gtid || ctxt->session) && gtid_manager_) {
        ctxt->written_gtid =
            mrs::monitored::get_last_gtid_for_metadata_response(session.get(),
                                                                gtid_manager_);
        if (get_options().metadata.gtid && !ctxt->written_gtid.empty()) {
          custom_metadata["gtid"] = ctxt->written_gtid;
        }
      }
      db.serialize_response(custom_metadata);

      return {std::move(db.response)};
    }

    slow_monitor_->execute([&]() { db.query_raw(session.get(), obj, values); },
                           session.get(), get_options().query.timeout);
  } catch (const mysqlrouter::MySQLSession::Error &e) {
    return handler_mysqlerror(e, db.get_sql_state());
  }

  if (entry_->autodetect_media_type) {
    log_debug("HandlerDbObjectFunction::handle_get - autodetection response");
    helper::MediaDetector md;
    auto detected_type = md.detect(db.response);

    return {std::move(db.response), detected_type};
  }

  if (entry_->media_type.has_value()) {
    return {std::move(db.response), entry_->media_type.value()};
  }

  return {std::move(db.response), helper::MediaType::typeUnknownBinary};
}

HttpResult HandlerDbObjectFunction::handle_get(rest::RequestContext *ctxt) {
  auto &requests_uri = ctxt->request->get_uri();
  const auto &query_kv = requests_uri.get_query_elements();

  if (may_use_routine_cache() && !own_write_of(ctxt)) {
    auto entry =
        response_cache_->lookup_routine(ctxt->request->get_uri(), {});
    if (entry) {
      if (entry->media_type.has_value())
        return {std::string{entry->data}, entry->media_type.value()};
      else if (entry->media_type_str.has_value())
        return {std::string{entry->data}, entry->media_type_str.value()};
      else
        return {std::string{entry->data}};
    }
  }

  auto res = call(ctxt, query_kv);

  if (may_use_routine_cache() && res.status == ::http::base::status_code::Ok) {
    auto entry = response_cache_->create_routine_entry(
        ctxt->request->get_uri(), {}, res.response, res.type);
  }

  return res;
}

HttpResult HandlerDbObjectFunction::handle_delete(rest::RequestContext *) {
  // restd: no REST async tasks, so nothing a routine can delete
  throw http::Error(HttpStatusCode::Forbidden);
}

uint32_t HandlerDbObjectFunction::get_access_rights() const {
  return HandlerDbObjectTable::get_access_rights() &
         (mrs::database::entry::Operation::valueRead |
          mrs::database::entry::Operation::valueCreate |
          mrs::database::entry::Operation::valueUpdate |
          mrs::database::entry::Operation::valueDelete);
}

}  // namespace handler
}  // namespace endpoint
}  // namespace mrs
