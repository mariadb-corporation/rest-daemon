/*
  Copyright (c) 2021, 2026, Oracle and/or its affiliates.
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

#include <initializer_list>
#include <optional>
#include <stdexcept>

#include "collector/destination_failover.h"
#include "collector/failover_monitor.h"
#include "helper/plugin_monitor.h"
#include "mrs/database/entry/universal_id.h"
#include "mrs/database/metadata_schema.h"
#include "mysql_rest_service_plugin_config.h"

#include <atomic>

#include "mysql/harness/destination.h"
#include "mysql/harness/logging/logging.h"
#include "mysql/harness/string_utils.h"
#include "mysql/harness/utility/container/generic.h"
#include "mysqlrouter/io_component.h"

IMPORT_LOG_FUNCTIONS()

namespace {

constexpr std::string_view kLocalPrefix{"local:"};

class DestinationStatic : public collector::DestinationProvider {
 public:
  DestinationStatic(const std::vector<Node> &nodes, const SslConfiguration &ssl)
      : nodes_{nodes}, ssl_{ssl} {}

  std::optional<Node> get_node(const WaitingOp) override {
    // Waiting operation is ignored, the list is static.
    if (nodes_.empty()) return {};

    // restd: an atomic counter, as every request thread that opens a
    // connection takes the next node (ThreadSanitizer)
    auto idx =
        nodes_idx_.fetch_add(1, std::memory_order_relaxed) % nodes_.size();
    return nodes_[idx];
  }

  bool is_node_supported(const Node &node) override {
    for (const auto &n : nodes_) {
      if (node == n) return true;
    }

    return false;
  }

  const SslConfiguration &get_ssl_configuration() override { return ssl_; }

  bool is_dynamic() const override { return false; }

 protected:
  std::vector<Node> nodes_;
  std::atomic<uint32_t> nodes_idx_{0};
  SslConfiguration ssl_;
};

/**
 * parse a comma-separated list of destinations.
 *
 * - host[:port], ipv4[:port], [ipv6]:port  (port defaults to 3306)
 * - local:/path/to/mysql.sock
 *
 * mrsd replacement for upstream's dependency on the routing plugin, which
 * provided the destinations of the `mysql_read_{write,only}_route` routes.
 */
std::vector<mysql_harness::Destination> parse_destinations(
    std::string_view option_name, const std::string &value) {
  std::vector<mysql_harness::Destination> result;

  for (auto part : mysql_harness::split_string(value, ',', false)) {
    mysql_harness::trim(part);

    if (part.starts_with(kLocalPrefix)) {
      auto path = part.substr(kLocalPrefix.size());
      if (path.empty()) {
        throw std::invalid_argument("empty socket path in option `" +
                                    std::string(option_name) + "`");
      }
      result.emplace_back(mysql_harness::LocalDestination(path));
      continue;
    }

    auto tcp_res = mysql_harness::make_tcp_destination(part);
    if (!tcp_res) {
      throw std::invalid_argument("invalid destination '" + part +
                                  "' in option `" + std::string(option_name) +
                                  "`: " + tcp_res.error().message());
    }
    auto tcp = std::move(*tcp_res);
    if (tcp.port() == 0) tcp.port(collector::kDefaultServerPort);

    result.emplace_back(std::move(tcp));
  }

  return result;
}

mysql_ssl_mode parse_ssl_mode(const std::string &value) {
  auto mode = mysql_harness::make_upper(value);

  if (mode.empty() || mode == "PREFERRED") return SSL_MODE_PREFERRED;
  if (mode == "DISABLED") return SSL_MODE_DISABLED;
  if (mode == "REQUIRED") return SSL_MODE_REQUIRED;
  if (mode == "VERIFY_CA") return SSL_MODE_VERIFY_CA;
  if (mode == "VERIFY_IDENTITY") return SSL_MODE_VERIFY_IDENTITY;

  throw std::invalid_argument(
      "invalid value '" + value +
      "' for option `mysql_ssl_mode`, expected one of DISABLED, PREFERRED, "
      "REQUIRED, VERIFY_CA, VERIFY_IDENTITY");
}

mrs::Configuration::FailoverMode parse_failover_mode(const std::string &value) {
  const auto mode = mysql_harness::make_lower(value);

  if (mode.empty() || mode == "none")
    return mrs::Configuration::FailoverMode::kNone;
  if (mode == "galera") return mrs::Configuration::FailoverMode::kGalera;
  if (mode == "replication")
    return mrs::Configuration::FailoverMode::kReplication;

  throw std::invalid_argument("invalid value '" + value +
                              "' for option `failover_mode`, expected one of "
                              "none, galera, replication");
}

std::shared_ptr<collector::DestinationProvider> create_destination(
    const std::string_view option_name, const std::string &destinations,
    const mrs::SslConfiguration &ssl) {
  if (destinations.empty()) return {};

  auto nodes = parse_destinations(option_name, destinations);
  if (nodes.empty()) {
    throw std::invalid_argument("option `" + std::string(option_name) +
                                "` contains no destinations");
  }

  return std::make_shared<DestinationStatic>(nodes, ssl);
}

}  // namespace

namespace mrs {

using namespace std::string_literals;

class UserConfigurationInfo {
 public:
  void operator()(const char *variable) {
    log_error(
        "MariaDB server account: '%s', set in the configuration file, "
        "must have a password stored in the keyring.",
        variable);
    log_info(
        "Please consult the MariaDB REST Service documentation on how to "
        "configure the server accounts for the REST service");
  }
};

PluginConfig::PluginConfig(const ConfigSection *section,
                           const std::optional<std::string> &router_name,
                           const uint32_t http_port)
    : mysql_harness::BasePluginConfig(section) {
  static const char *kKeyringAttributePassword = "password";
  // restd: the options lost upstream's mysql_ prefix; an option given under
  // its old name is read from there, with a deprecation warning
  const auto string_option = [&](const char *name, const char *old_name) {
    if (!section->has(name) && section->has(old_name)) {
      log_warning(
          "Option '%s' of section [%s] is deprecated, use '%s' instead.",
          old_name, section->name.c_str(), name);
      return get_option(section, old_name, StringOption{});
    }
    return get_option(section, name, StringOption{});
  };
  mysql_user_ = string_option("metadata_user", "mysql_user");
  mysql_user_data_access_ =
      string_option("data_user", "mysql_user_data_access");
  destinations_rw_ = string_option("read_write_destinations",
                                   "mysql_read_write_destinations");
  destinations_ro_ = string_option("read_only_destinations",
                                   "mysql_read_only_destinations");

  destination_ssl_.ssl_mode_ =
      parse_ssl_mode(string_option("ssl_mode", "mysql_ssl_mode"));
  destination_ssl_.ssl_ca_file_ = string_option("ssl_ca", "mysql_ssl_ca");
  destination_ssl_.ssl_ca_path_ =
      string_option("ssl_capath", "mysql_ssl_capath");
  destination_ssl_.ssl_crl_file_ = string_option("ssl_crl", "mysql_ssl_crl");
  destination_ssl_.ssl_crl_path_ =
      string_option("ssl_crlpath", "mysql_ssl_crlpath");
  destination_ssl_.ssl_curves_ =
      string_option("ssl_curves", "mysql_ssl_curves");
  destination_ssl_.ssl_ciphers_ =
      string_option("ssl_cipher", "mysql_ssl_cipher");
  destination_ssl_.tls_version_ =
      string_option("tls_version", "mysql_tls_version");
  // restd: the daemon's id is a UUID (upstream: router_id, an integer)
  {
    const auto id = get_option(section, "rest_daemon_id", StringOption{});
    mrs::database::entry::UniversalId uid;
    if (id.size() != 36 ||
        !mrs::database::entry::UniversalId::from_text(&uid, id.data(),
                                                      id.size()))
      throw std::invalid_argument(
          "option `rest_daemon_id`: '" + id +
          "' is not a UUID (xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx)");
    rest_daemon_id_ = uid.to_uuid_string();
  }
  // restd: the metadata schema name, for every statement on the metadata and
  // the role names derived from it
  metadata_schema_ = get_option(section, "metadata_schema", StringOption{});
  try {
    mrs::database::set_metadata_schema(metadata_schema_);
  } catch (const std::invalid_argument &e) {
    throw std::invalid_argument("option `metadata_schema`: "s + e.what());
  }
  metadata_refresh_interval_ =
      get_option(section, k_option_metadata_refresh, MilliSecondsOption{});
  router_name_ = router_name;
  http_port_ = http_port;

  if (mysql_user_data_access_.empty()) {
    mysql_user_data_access_ = mysql_user_;
  }

  if (metadata_refresh_interval_.count() == 0)
    throw std::logic_error(
        "`metadata_refresh_interval` option, must be greater than zero.");

  mysql_user_password_ = get_keyring_value<UserConfigurationInfo>(
      mysql_user_, kKeyringAttributePassword);
  mysql_user_data_access_password_ =
      get_keyring_value(mysql_user_data_access_, kKeyringAttributePassword);
  jwt_secret_ = get_keyring_value("rest-user", "jwt_secret");

  // validate early, so configuration errors are reported during init().
  (void)parse_destinations("read_write_destinations", destinations_rw_);
  (void)parse_destinations("read_only_destinations", destinations_ro_);

  failover_mode_ = parse_failover_mode(
      get_option(section, k_option_failover_mode, StringOption{}));
  failover_check_interval_ = get_option(
      section, k_option_failover_check_interval, MilliSecondsOption{0.01});
  // whole seconds: the client library's timeouts have no finer unit
  failover_check_timeout_ = std::chrono::seconds{get_option(
      section, k_option_failover_check_timeout, IntOption<uint32_t>{1, 3600})};
  failover_failback_delay_ = get_option(
      section, k_option_failover_failback_delay, MilliSecondsOption{0});
  failover_sync_reads_ =
      get_option(section, k_option_failover_sync_reads, mysql_harness::BoolOption{});
  failover_discover_nodes_ = get_option(
      section, k_option_failover_discover_nodes, mysql_harness::BoolOption{});
  // at most a year: the selector counts it in the clock's unit, which a
  // value without bound overflows
  failover_max_replica_lag_ =
      get_option(section, k_option_failover_max_replica_lag,
                 MilliSecondsOption{0, 365 * 24 * 3600.0});
  if (failover_mode_ != FailoverMode::kReplication &&
      section->has(k_option_failover_max_replica_lag))
    throw std::invalid_argument("option `" + k_option_failover_max_replica_lag +
                                "` needs `failover_mode=replication`");
  // Galera's: a replica has no member list, and nothing to make a read wait
  // for but the GTID of `$asof`
  if (failover_mode_ == FailoverMode::kReplication) {
    for (const auto &option :
         {k_option_failover_sync_reads, k_option_failover_discover_nodes}) {
      if (section->has(option))
        throw std::invalid_argument("option `" + option +
                                    "` needs `failover_mode=galera`");
    }
  }

  wait_for_metadata_schema_access_ =
      get_option(section, "wait_for_metadata_schema_access", SecondsOption{});

  developer_ = get_option(section, "developer", StringOption{});
  developer_debug_port_ =
      get_option(section, "developer_debug_port", StringOption{});
}

void PluginConfig::init_failover() {
  using collector::DestinationFailover;
  using collector::FailoverMonitor;
  const auto mode = failover_mode_ == FailoverMode::kReplication
                        ? FailoverMonitor::Mode::kReplication
                        : FailoverMonitor::Mode::kGalera;
  const FailoverMonitor::Options options{failover_check_interval_,
                                         failover_check_timeout_,
                                         failover_failback_delay_,
                                         failover_discover_nodes_,
                                         mode,
                                         failover_max_replica_lag_};
  const auto read_only =
      parse_destinations("read_only_destinations", destinations_ro_);

  // MrsModule starts and stops it
  failover_monitor_ = std::make_shared<FailoverMonitor>(
      parse_destinations("read_write_destinations", destinations_rw_),
      read_only, options,
      FailoverMonitor::session_probes(
          {mysql_user_, mysql_user_password_, destination_ssl_},
          options.check_timeout, mode));
  provider_rw_ = std::make_shared<DestinationFailover>(
      failover_monitor_, DestinationFailover::Role::kReadWrite,
      destination_ssl_);
  // without read-only destinations the reads go to the writer as well
  if (!read_only.empty())
    provider_ro_ = std::make_shared<DestinationFailover>(
        failover_monitor_, DestinationFailover::Role::kReadOnly,
        destination_ssl_);
}

bool PluginConfig::init_runtime_configuration() {
  if (failover_mode_ != FailoverMode::kNone) {
    init_failover();
  } else {
    provider_rw_ = create_destination("read_write_destinations",
                                      destinations_rw_, destination_ssl_);
    provider_ro_ = create_destination("read_only_destinations",
                                      destinations_ro_, destination_ssl_);
  }

  log_debug("destinations_rw_=%s", destinations_rw_.c_str());
  log_debug("destinations_ro_=%s", destinations_ro_.c_str());

  if (!provider_ro_) provider_ro_ = provider_rw_;

  is_https_ = HttpServerComponent::get_instance().is_ssl_configured();
  // restd: a cached connection for each thread that may run a request: the
  // HTTP server's request threads, or without them the I/O threads.
  const auto num_of_io_threads =
      IoComponent::get_instance().io_threads().size();
  const auto num_of_request_threads =
      HttpServerComponent::get_instance().request_threads();
  default_mysql_cache_instances_ =
      std::max(num_of_io_threads, num_of_request_threads) + 3;
  return true;
}

bool PluginConfig::is_required(std::string_view option) const {
  if (option == "metadata_user") return true;
  if (option == "read_write_destinations") return true;
  if (option == "rest_daemon_id") return true;

  return false;
}

std::string PluginConfig::get_default(std::string_view option) const {
  if (option == k_option_metadata_refresh) return "5";
  if (option == "wait_for_metadata_schema_access") return "0";
  if (option == k_option_failover_mode) return "none";
  if (option == k_option_failover_check_interval) return "1";
  if (option == k_option_failover_check_timeout) return "2";
  if (option == k_option_failover_failback_delay) return "30";
  if (option == k_option_failover_max_replica_lag) return "10";
  if (option == k_option_failover_sync_reads) return "1";
  if (option == k_option_failover_discover_nodes) return "0";
  if (option == "metadata_schema")
    return std::string(mrs::database::kMetadataSchemaBaseName);

  return {};
}

}  // namespace mrs
