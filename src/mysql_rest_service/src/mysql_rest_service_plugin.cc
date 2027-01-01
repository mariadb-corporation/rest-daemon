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

#include <algorithm>  // max
#include <array>
#include <map>
#include <memory>  // unique_ptr
#include <mutex>
#include <set>
#include <stdexcept>  // runtime_error
#include <string>
#include <thread>
#include <vector>

#include <mysql.h>  // mysql_library_init

#include "my_thread.h"     // NOLINT(build/include_subdir)
#include "mysqld_error.h"  // NOLINT(build/include_subdir)
#include "socket_operations.h"
#include "mrs/database/metadata_schema.h"

#include "keyring/keyring_manager.h"
#include "mysql/harness/loader.h"
#include "mysql/harness/logging/logging.h"
#include "mysql/harness/logging/registry.h"
#include "mysql/harness/plugin.h"
#include "mysqlrouter/mysql_rest_service_export.h"
#include "mysqlrouter/server_compatibility.h"

#include "collector/failover_monitor.h"
#include "collector/mysql_cache_manager.h"
#include "helper/plugin_monitor.h"
#include "helper/task_control.h"
#include "mrs/authentication/auth_handler_factory.h"
#include "mrs/database/metadata_logger.h"
#include "mrs/database/query_factory_proxy.h"
#include "mrs/database/query_router_info.h"
#include "mrs/database/schema_monitor.h"
#include "mrs/database/slow_query_monitor.h"
#include "mrs/endpoint/handler/handler_debug.cc"  // NOLINT(bugprone-suspicious-include)
#include "mrs/endpoint_configuration.h"
#include "mrs/endpoint_manager.h"
#include "mrs/gtid_manager.h"
#include "mrs/observability/entities_manager.h"
#include "mrs/router_observation_entities.h"
#include "mysql/harness/logging/logger_plugin.h"
#include "mysql_rest_service_plugin_config.h"
#include "mysqlrouter/http_constants.h"
#include "mysqlrouter/rest_api_component.h"
#include "mysqlrouter/rest_api_utils.h"
#include "mysqlrouter/router_config_utils.h"

#include "supported_mysql_rest_service_options.h"

IMPORT_LOG_FUNCTIONS()

// restd: the configuration section (and so the plugin's file name and the
// log sink name) is [mariadb_rest_service]; [mysql_rest_service] is still
// accepted by the daemon (renamed on loading, with a deprecation warning)
static constexpr const char kSectionName[]{"mariadb_rest_service"};

namespace {

void trace_error(const char *variable_user, const char *access,
                 const char *role, const mysqlrouter::MySQLSession::Error &e) {
  if (e.code() == ER_INVALID_ROLE) {
    log_error(
        "MariaDB server account, set in '%s' (REST service %s access), "
        "must be granted with '%s' role.",
        variable_user, access, role);
    log_info(
        "Please consult the MariaDB REST Service documentation on how to "
        "configure the server accounts for the REST service");
    return;
  }

  log_error(
      "User configured in '%s' variable, couldn't connect to the MariaDB server. "
      "The process failed with %u error: %s",
      variable_user, e.code(), e.message().c_str());
}

std::optional<std::string> find_existing_routers(
    mysqlrouter::MySQLSession *session, const std::string &router_name,
    const std::string &address) {
  mrs::database::QueryRouterInfo q;
  return q.find_existing_router_instances(session, router_name, address);
}

}  // namespace

// restd: the failover state, next to the [rest_daemon] plugin's
// /daemon/status and behind the same realm
class RestFailoverStatus : public RestApiHandler {
 public:
  static constexpr const char path_regex[] = "^/daemon/failover$";

  RestFailoverStatus(const std::string &require_realm,
                     std::shared_ptr<collector::FailoverMonitor> monitor)
      : RestApiHandler(require_realm, HttpMethod::Get),
        monitor_{std::move(monitor)} {}

  bool on_handle_request(http::base::Request &req, const std::string &,
                         const std::vector<std::string> &) override {
    if (!ensure_no_params(req)) return true;

    req.get_output_headers().add("Content-Type", "application/json");
    req.send_reply(HttpStatusCode::Ok, "Ok", monitor_->snapshot()->to_json());
    return true;
  }

 private:
  const std::shared_ptr<collector::FailoverMonitor> monitor_;
};

// restd: the endpoint in the OpenAPI document the REST API serves
void failover_spec_adder(RestApiComponent::JsonDocument &spec_doc) {
  static const char kPath[] = R"({
    "get": {
      "tags": ["app"],
      "description": "Get the state of the failover: of a Galera Cluster, or of a primary with replicas",
      "responses": {
        "200": {
          "description": "the nodes and what the daemon sends to them",
          "schema": {"$ref": "#/definitions/FailoverStatus"}
        }
      }
    }
  })";
  static const char kDefinition[] = R"({
    "type": "object",
    "properties": {
      "mode": {"type": "string", "enum": ["galera", "replication"]},
      "writer": {"type": "string", "x-nullable": true},
      "nodes": {
        "type": "array",
        "items": {
          "type": "object",
          "properties": {
            "address": {"type": "string"},
            "readWrite": {"type": "boolean"},
            "readOnly": {"type": "boolean"},
            "discovered": {"type": "boolean"},
            "state": {
              "type": "string",
              "enum": ["synced", "desynced", "primary", "replica",
                       "replica, not replicating", "read-only", "unusable",
                       "unknown"]
            },
            "reason": {"type": "string"},
            "serverReadOnly": {"type": "boolean"},
            "position": {"type": "string"},
            "lagSeconds": {"type": "number"},
            "writes": {"type": "boolean"},
            "reads": {"type": "boolean"}
          }
        }
      }
    }
  })";

  auto &allocator = spec_doc.GetAllocator();
  const auto set = [&](const char *pointer, const char *json) {
    RestApiComponent::JsonDocument value{&allocator};
    value.Parse(json);
    RestApiComponent::JsonPointer{pointer}.Set(spec_doc, value, allocator);
  };
  set("/paths/~1daemon~1failover", kPath);
  set("/definitions/FailoverStatus", kDefinition);
}

class MrsModule {
 public:
  MrsModule(const ::mrs::Configuration &c) : configuration{c} {
    mrs::initialize_entities(&entities_manager);
  }

  virtual ~MrsModule() = default;

  void init() {
    using namespace std::chrono_literals;
    const auto end_time = std::chrono::system_clock::now() +
                          configuration.wait_for_metadata_schema_access_;
    const auto kStep = 500ms;

    while (!init(std::chrono::system_clock::now() >= end_time)) {
      const auto timeout_left = end_time - std::chrono::system_clock::now();
      std::this_thread::sleep_for(timeout_left > kStep ? kStep : timeout_left);
    }
  }

  bool init(bool fail_on_no_role_granted) {
    using namespace mysqlrouter;
    // upstream called mysys' my_init() here (ODR workaround); with the
    // public client library the equivalent is mysql_library_init().
    mysql_library_init(0, nullptr, nullptr);
    collector::MysqlCacheManager::CachedObject conn1;

    try {
      conn1 = mysql_connection_cache.get_instance(
          collector::kMySQLConnectionMetadataRO, true);

      check_version_compatibility(conn1.get());
    } catch (const MySQLSession::Error &e) {
      if (!fail_on_no_role_granted &&
          (e.code() == ER_INVALID_ROLE ||
           e.code() == ER_ACCESS_DENIED_ERROR ||
           e.code() == ER_ACCESS_DENIED_NO_PASSWORD_ERROR)) {
        return false;
      }
      trace_error("metadata_user", "metadata",
                  mrs::database::metadata_role("meta_provider").c_str(), e);
      throw std::runtime_error(
          "Can't start the MariaDB REST Service, because connection to the "
          "MariaDB server failed. For more information look at previous "
          "error messages.");
    }

    try {
      auto conn2 = mysql_connection_cache.get_instance(
          collector::kMySQLConnectionUserdataRO, true);

      check_version_compatibility(conn2.get());
    } catch (const MySQLSession::Error &e) {
      if (!fail_on_no_role_granted &&
          (e.code() == ER_INVALID_ROLE ||
           e.code() == ER_ACCESS_DENIED_ERROR ||
           e.code() == ER_ACCESS_DENIED_NO_PASSWORD_ERROR)) {
        return false;
      }
      trace_error("data_user", "user-data",
                  mrs::database::metadata_role("data_provider").c_str(), e);
      throw std::runtime_error(
          "Can't start the MariaDB REST Service, because connection to the "
          "MariaDB server failed. For more information look at previous "
          "error messages.");
    }

    auto socket_ops = mysql_harness::SocketOperations::instance();
    std::string address;
    try {
      address = socket_ops->get_local_hostname();
    } catch (
        const mysql_harness::SocketOperations::LocalHostnameResolutionError &) {
      address = mrs::kHostOnResolveFailed;
    }

    std::string name;
    if (configuration.router_name_) {
      name = *configuration.router_name_;
    } else {
      name = address + ":" + std::to_string(configuration.http_port_);
    }

    const auto existing_id_maybe =
        find_existing_routers(conn1.get(), name, address);
    if (existing_id_maybe &&
        *existing_id_maybe != configuration.rest_daemon_id_) {
      throw std::runtime_error(
          "Metadata already contains a REST daemon registered as '" + name +
          "' at '" + address + "' with id: " + *existing_id_maybe +
          ", configured id: " + configuration.rest_daemon_id_);
    }

    return true;
  }

  virtual void start() {
    // restd: the connections need to know the nodes to go to: wait for the
    // first answers, but not for a node that doesn't answer
    if (auto &failover = configuration.failover_monitor_) {
      if (configuration.failover_mode_ ==
          mrs::Configuration::FailoverMode::kReplication) {
        log_system("Failover: following the primary and its replicas of %s",
                   configuration.destinations_rw_.c_str());
        // what a node has is polled anyway: a read with `$asof` needn't
        // ask, and a node that lost transactions isn't trusted for long
        failover->set_position_observer([this](const auto &node,
                                               const std::string &position) {
          gtid_manager.reinitialize(node, mrs::database::to_position(position));
        });
      } else {
        log_system("Failover: following the Galera Cluster of %s",
                   configuration.destinations_rw_.c_str());
      }
      failover->start();
      failover->wait_for(
          [](const auto &s) { return s.writer.has_value() || s.complete; });
      if (const auto &realm = configuration.status_realm_) {
        auto &rest_api = RestApiComponent::get_instance();
        failover_status.emplace(
            rest_api, RestFailoverStatus::path_regex,
            std::make_unique<RestFailoverStatus>(*realm, failover));
        // run now, or when the REST API starts
        rest_api.try_process_spec(failover_spec_adder);
      }
    }
    init();
    slow_monitor.start();
    metadata_logger.start(&configuration, &mysql_connection_cache);
    // must be called last
    mrs_monitor.start();
  }

  virtual void stop() {
    // restd: first, so that nothing keeps waiting for a usable node
    if (failover_status) {
      // nothing to remove if it ran
      RestApiComponent::get_instance().remove_process_spec(failover_spec_adder);
      failover_status.reset();
    }
    if (auto &failover = configuration.failover_monitor_) failover->stop();
    slow_monitor.stop();
    mrs_monitor.stop();
    // metadata_logger has to be stopped after mrs_monitor
    metadata_logger.stop();
  }

  void reset() {
    if (auto &failover = configuration.failover_monitor_) failover->reset();
    slow_monitor.reset();
    mrs_monitor.reset();
  }

  using AuthHandlerFactory = mrs::authentication::AuthHandlerFactory;
  using AuthorizeManager = mrs::authentication::AuthorizeManager;

  const ::mrs::Configuration &configuration;
  std::optional<RestApiComponentPath> failover_status;
  std::shared_ptr<mrs::interface::EndpointConfiguration> endpoint_configuration{
      std::make_shared<mrs::EndpointConfiguration>(configuration)};
  const std::string jwt_secret;
  mrs::database::QueryFactoryProxy query_factory{
      std::make_shared<mrs::database::QueryFactory>()};
  collector::MysqlCacheManager mysql_connection_cache{configuration};
  mrs::GtidManager gtid_manager;
  std::shared_ptr<AuthHandlerFactory> auth_handler_factory{
      std::make_shared<AuthHandlerFactory>(&query_factory)};
  AuthorizeManager authentication{
      endpoint_configuration, &mysql_connection_cache,
      configuration.jwt_secret_, &query_factory, auth_handler_factory};
  mrs::ResponseCache response_cache{"responseCache",
                                    mrs::k_default_response_cache_size};
  mrs::ResponseCache file_cache{"fileCache"};
  mrs::database::SlowQueryMonitor slow_monitor{configuration,
                                               &mysql_connection_cache};
  mrs::database::MetadataLogger &metadata_logger{
      mrs::database::MetadataLogger::instance()};

  mrs::EndpointManager mrds_object_manager{endpoint_configuration,
                                           &mysql_connection_cache,
                                           &authentication,
                                           &gtid_manager,
                                           nullptr,
                                           &response_cache,
                                           &file_cache,
                                           &slow_monitor};
  mrs::observability::EntitiesManager entities_manager;

  /**
   * Class responsible for monitoring changes in MRS schema
   *
   * This class fetches the changes in MRS and distributes them to
   * different "manager" classes.
   */
  mrs::database::SchemaMonitor mrs_monitor{
      configuration,   &mysql_connection_cache, &mrds_object_manager,
      &authentication, &entities_manager,       &gtid_manager,
      &query_factory,  &response_cache,         &file_cache,
      &slow_monitor,   &metadata_logger};
};

using HandlerDebug = mrs::endpoint::handler::HandlerDebug;
using HandlerCallback = mrs::endpoint::handler::HandlerCallback;
using HandlerConfiguration = mrs::interface::RestHandler::Configuration;

template <typename T>
class HttpControl : public T, HandlerCallback {
 public:
  template <typename... Args>
  HttpControl(Args &&...args) : T(std::forward<Args>(args)...) {
    handler_debug = std::make_shared<mrs::endpoint::handler::HandlerDebug>(
        static_cast<HandlerCallback *>(this));
    handler_debug->initialize(HandlerConfiguration());
  }

  void handler_start() override { T::task_resume(); }

  void handler_stop() override { T::task_suspend(); }

  std::shared_ptr<mrs::endpoint::handler::HandlerDebug> handler_debug;
};

static std::unique_ptr<mrs::PluginConfig> g_mrs_configuration;
static std::unique_ptr<MrsModule> g_mrds_module;
// restd: a stop request can come (SIGTERM) before run() has created the
// module; run() must not start one then, it would wait for a stop that
// already happened, and the daemon would hang instead of exiting.
static std::mutex g_mrds_module_mutex;
static bool g_stop_requested{false};

static void init_metadata_logger(
    const mysql_harness::Config *config,
    const mysql_harness::ConfigSection *mrs_section) {
  if (!mysql_harness::logging::handler_registered(kSectionName)) return;

  // 'mariadb_rest_service' is configured as a sink, figure out the log level and
  // create a sink
  using mysql_harness::logging::get_default_log_level;
  using mysql_harness::logging::log_level_from_string;
  using mysql_harness::logging::LogLevel;

  LogLevel log_level;
  static constexpr const char *kLogLevel = "level";
  if (mrs_section->has(kLogLevel)) {
    log_level = log_level_from_string(mrs_section->get(kLogLevel));
  } else {
    log_level = get_default_log_level(*config);
  }

  mrs::database::MetadataLogger::instance().init(log_level);
}

static void init(mysql_harness::PluginFuncEnv *env) {
  log_debug("init");
  const mysql_harness::AppInfo *info = get_app_info(env);

  if (info == nullptr || nullptr == info->config) {
    return;
  }

  // assume there is only one section for us
  try {
    auto sections = info->config->get(kSectionName);

    if (sections.empty())
      throw std::invalid_argument(
          "Missing configuration section [mariadb_rest_service].");

    if (1 < sections.size())
      throw std::invalid_argument(
          std::string("Found another config-section '") + kSectionName +
          "', only one allowed");

    init_metadata_logger(info->config, sections.front());

    g_mrs_configuration.reset(new mrs::PluginConfig(
        sections.front(),
        get_configured_router_name(*info->config, kDefaultHttpPort),
        get_configured_http_port(*info->config, kDefaultHttpPort)));
    // Only behind a realm: the answer names the nodes and carries their
    // error texts, which are not for everyone who reaches the HTTP port.
    for (const auto *section : info->config->sections()) {
      if (section->name == "rest_daemon" && section->has("require_realm") &&
          !section->get("require_realm").empty())
        g_mrs_configuration->status_realm_ = section->get("require_realm");
    }

  } catch (const std::invalid_argument &exc) {
    set_error(env, mysql_harness::kConfigInvalidArgument, "%s", exc.what());
  } catch (const std::exception &exc) {
    set_error(env, mysql_harness::kRuntimeError, "%s", exc.what());
  } catch (...) {
    set_error(env, mysql_harness::kUndefinedError, "Unexpected exception");
  }
}

static void run(mysql_harness::PluginFuncEnv *env) {
  my_thread_self_setname("restd main");
  log_debug("run");
  using namespace std::chrono_literals;
  try {
    // restd: upstream waited here for the routing plugins that provided the
    // destinations; they are now configured directly in this section.
    if (g_mrs_configuration->init_runtime_configuration()) {
      MrsModule *module;
      {
        std::lock_guard<std::mutex> lock{g_mrds_module_mutex};
        if (g_stop_requested) return;
        if (getenv("_MRS_CONTROL_START")) {
          g_mrds_module.reset(new HttpControl<helper::TaskControl<MrsModule>>(
              *g_mrs_configuration));
        } else {
          g_mrds_module.reset(new MrsModule(*g_mrs_configuration));
        }
        module = g_mrds_module.get();
      }

      // a stop() from now on reaches the module, also one that comes
      // before start(): its parts don't start once stopped
      module->start();
    }
  } catch (const std::invalid_argument &exc) {
    set_error(env, mysql_harness::kConfigInvalidArgument, "%s", exc.what());
  } catch (const std::runtime_error &exc) {
    set_error(env, mysql_harness::kRuntimeError, "%s", exc.what());
  } catch (const std::exception &exc) {
    log_debug("New exception %s", exc.what());
    set_error(env, mysql_harness::kRuntimeError, "%s", exc.what());
  }
}

static void stop(mysql_harness::PluginFuncEnv * /* env */) {
  log_debug("stop");
  if (g_mrs_configuration) g_mrs_configuration->service_monitor_->abort();
  std::lock_guard<std::mutex> lock{g_mrds_module_mutex};
  g_stop_requested = true;
  if (g_mrds_module) g_mrds_module->stop();
}

static void deinit(mysql_harness::PluginFuncEnv * /* env */) {
  log_debug("deinit");
  if (g_mrs_configuration) g_mrs_configuration->service_monitor_->abort();
  g_mrds_module.reset();
  g_mrs_configuration.reset();

  mrs::database::MetadataLogger::instance().deinit();
}

#ifndef HAVE_JIT_EXECUTOR_PLUGIN
static std::array<const char *, 3> required = {{"logger", "http_server", "io"}};
#else
static std::array<const char *, 4> required = {
    {"logger", "http_server", "io", "jit_executor"}};
#endif

extern "C" {
mysql_harness::Plugin MYSQL_REST_SERVICE_EXPORT
    harness_plugin_mariadb_rest_service = {
        mysql_harness::PLUGIN_ABI_VERSION,       // abi-version
        mysql_harness::ARCHITECTURE_DESCRIPTOR,  // arch-descriptor
        "MARIADB_REST_SERVICE", VERSION_NUMBER(0, 0, 1),
        // requires
        required.size(), required.data(),
        // conflicts
        0, nullptr,
        init,    // init
        deinit,  // deinit
        run,     // run
        stop,    // on_signal_stop
        false,   // signals ready
        mysql_rest_service_supported_options.size(),
        mysql_rest_service_supported_options.data(),
};
}
