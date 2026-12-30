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
  Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
*/

#include "mrsd_setup.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <system_error>

#ifndef _WIN32
#include <sys/stat.h>  // chmod
#endif

#include "bootstrap_mysql_account.h"
#include "certificate_handler.h"
#include "collector/destination_provider.h"
#include "collector/galera_selector.h"
#include "config_section_printer.h"
#include "keyring/keyring_manager.h"
#include "mrs/database/metadata_schema.h"
#include "mrs/database/query_version.h"
#include "my_macros.h"  // IF_WIN
#include "mysql/harness/config_option.h"
#include "mysql/harness/config_parser.h"
#include "mysql/harness/filesystem.h"
#include "mysql/harness/supported_config_options.h"
#include "mysql/harness/vt100.h"
#include "mysqld_error.h"
#include "mysqlrouter/default_paths.h"
#include "mysqlrouter/http_constants.h"
#include "mysqlrouter/router_config_utils.h"
#include "mysqlrouter/server_compatibility.h"
#include "mysqlrouter/sys_user_operations.h"
#include "mysqlrouter/utils.h"
#include "print_version.h"
#include "random_generator.h"
#include "router_config.h"  // MRSD_PROGRAM_NAME, MYSQL_ROUTER_PACKAGE_NAME
#include "socket_operations.h"
#include "mrsd/copyright_notice.h"

using mysql_harness::Path;
using mysqlrouter::MySQLSession;
using namespace std::string_literals;

namespace {

constexpr const char kConfigMrsSection[] = "mariadb_rest_service";
constexpr const char kKeyringAttributePassword[] = "password";
constexpr const char kHostOnResolveFailed[] = "unknown";
constexpr uint16_t kDefaultSetupHttpPort = 8443;
constexpr size_t kMaxRouterNameLength = 255;  // metadata router.router_name
constexpr size_t kHelpScreenWidth = 72;
constexpr size_t kHelpScreenIndent = 8;

// file names in the deployment directory
const std::string kConfigFileName = MRSD_PROGRAM_NAME ".conf";
const std::string kMasterKeyFileName = MRSD_PROGRAM_NAME ".key";
const std::string kPidFileName = MRSD_PROGRAM_NAME ".pid";
constexpr const char kKeyringFileName[] = "keyring";
constexpr const char kCaKeyFileName[] = "ca-key.pem";
constexpr const char kCaCertFileName[] = "ca.pem";
constexpr const char kRouterKeyFileName[] = "restd-key.pem";
constexpr const char kRouterCertFileName[] = "restd-cert.pem";

// restd: `<prefix>_<random>`; upstream put the integer router id between
// them, a UUID would not fit the 32 characters
std::string generate_username(const std::string &prefix) {
  constexpr unsigned kNumRandomChars = 12;
  constexpr unsigned kMaxUsernameChars = 32;

  using RandomGen = mysql_harness::RandomGeneratorInterface;
  const std::string username_prefix = prefix + "_";

  return username_prefix +
         mysql_harness::RandomGenerator().generate_identifier(
             std::min<unsigned>(kMaxUsernameChars - username_prefix.length(),
                                kNumRandomChars),
             RandomGen::AlphabetDigits | RandomGen::AlphabetLowercase);
}

bool is_valid_conf_ident(const std::string &name) {
  if (name.empty()) return false;

  return std::all_of(name.begin(), name.end(),
                     mysql_harness::is_valid_conf_ident_char);
}

bool is_false(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(), ::tolower);
  return value == "0" || value == "false" || value == "no" || value == "off";
}

void make_directory(const std::string &dir, mysql_harness::AutoCleaner &cleaner,
                    bool remove_on_failure) {
  const int err = mysql_harness::mkdir(dir, mysql_harness::kStrictDirectoryPerm);
  if (err == 0) {
    if (remove_on_failure) cleaner.add_directory_delete(dir, true);
    return;
  }
  if (err == EEXIST && Path(dir).is_directory()) return;

  throw std::system_error(std::error_code{err, std::generic_category()},
                          "Could not create directory '" + dir + "'");
}

void make_private(const std::string &file, bool read_only_for_local_service) {
  try {
    mysql_harness::make_file_private(file, read_only_for_local_service);
  } catch (const std::system_error &e) {
#ifdef _WIN32
    // filesystems that can't set permissions (FAT, network shares)
    if (e.code() !=
        std::error_code(ERROR_INVALID_FUNCTION, std::system_category()))
#endif
      throw;
  }
}

std::ofstream open_for_writing(const std::string &file) {
  std::ofstream os(file, std::ios::out | std::ios::trunc);
  if (!os) {
    throw std::system_error(std::error_code{errno, std::generic_category()},
                            "Could not open '" + file + "' for writing");
  }
  return os;
}

}  // namespace

MrsdSetup::MrsdSetup(std::ostream &out_stream, std::ostream &err_stream)
    : out_stream_(out_stream), accounts_cleaner_(err_stream) {}

std::string MrsdSetup::get_version_line() const {
  std::string version_string;
  build_version(std::string(MYSQL_ROUTER_PACKAGE_NAME), &version_string);
  return version_string;
}

void MrsdSetup::prepare_command_options() {
  using OptionNames = CmdOption::OptionNames;

  arg_handler_.clear_options();

  arg_handler_.add_option(
      OptionNames({"-d", "--directory"}),
      "Directory of the deployment: configuration, keyring, TLS "
      "certificates, logs and start/stop scripts. Created if it doesn't "
      "exist. Without it, the deployment uses the default folders (see "
      MRSD_PROGRAM_NAME " --help), e.g. for the deb/rpm packages.",
      CmdOptionValueReq::required, "directory",
      [this](const std::string &value) {
        if (value.empty()) {
          throw std::runtime_error("Value for --directory can't be empty");
        }
        directory_ = value;
      });
#ifndef _WIN32
  arg_handler_.add_option(
      OptionNames({"-u", "--user"}),
      "System account that runs " MRSD_PROGRAM_NAME
      " (e.g. the packages' service account): owner of the files the setup "
      "creates. Needs root.",
      CmdOptionValueReq::required, "username",
      [this](const std::string &value) {
        if (value.empty()) {
          throw std::runtime_error("Value for --user can't be empty");
        }
        user_ = value;
      });
#endif
  arg_handler_.add_option(
      OptionNames({"--force"}),
      "Overwrite an existing configuration in the directory (it is backed "
      "up to " +
          kConfigFileName + ".bak).",
      CmdOptionValueReq::none, "", [this](const std::string &) {
        force_ = true;
      });
  arg_handler_.add_option(
      OptionNames({"--name"}),
      "Name of this instance in the REST metadata (default: "
      "<hostname>:<HTTP port>).",
      CmdOptionValueReq::required, "name", [this](const std::string &value) {
        if (value.find_first_of("\r\n") != std::string::npos) {
          throw std::runtime_error("Value for --name contains a line break");
        }
        if (value.length() > kMaxRouterNameLength) {
          throw std::runtime_error("Value for --name is too long (max " +
                                   std::to_string(kMaxRouterNameLength) + ")");
        }
        name_ = value;
      });
  arg_handler_.add_option(
      OptionNames({"--report-host"}),
      "Host name of this instance to store in the REST metadata (default: the "
      "local host name).",
      CmdOptionValueReq::required, "host", [this](const std::string &value) {
        if (value.empty()) {
          throw std::runtime_error("Value for --report-host can't be empty");
        }
        report_host_ = value;
      });
  arg_handler_.add_option(
      OptionNames({"--socket"}),
      "Connect to the MariaDB server through this Unix socket (the server URI "
      "must use 'localhost'); also used by the configured instance.",
      CmdOptionValueReq::required, "path",
      [this](const std::string &value) { socket_ = value; });
  arg_handler_.add_option(
      OptionNames({"--failover-nodes"}),
      "The other nodes of the Galera Cluster the MariaDB server belongs to, "
      "or the replicas of the MariaDB server, as host[:port],... Turns the "
      "failover on. With a Galera Cluster (failover_mode=galera) writes go "
      "to the server, and to these nodes in this order when it fails; reads "
      "go to all of them. With replicas (failover_mode=replication) writes "
      "go to the server, or to the replica that is made the primary in its "
      "place; reads go to the replicas.",
      CmdOptionValueReq::required, "nodes", [this](const std::string &value) {
        for (auto node : mysql_harness::split_string(value, ',', false)) {
          mysql_harness::trim(node);
          // "db2, ": no node without a host, which would be this host
          if (node.empty()) continue;
          auto tcp = mysql_harness::make_tcp_destination(node);
          if (!tcp) {
            throw std::runtime_error("--failover-nodes: invalid node '" + node +
                                     "': " + tcp.error().message());
          }
          if (tcp->port() == 0) tcp->port(collector::kDefaultServerPort);
          failover_nodes_.push_back(std::move(*tcp));
        }
        if (failover_nodes_.empty()) {
          throw std::runtime_error("Value for --failover-nodes can't be empty");
        }
      });
  arg_handler_.add_option(
      OptionNames({"--failover-mode"}),
      "With --failover-nodes: what the MariaDB server and the nodes are, "
      "'galera' or 'replication'. Default: found by asking the server; a "
      "node of a Galera Cluster is taken for one. Needed to follow the "
      "asynchronous replicas of a Galera node.",
      CmdOptionValueReq::required, "mode", [this](const std::string &value) {
        // any case, as failover_mode in the configuration
        failover_mode_ = mysql_harness::make_lower(value);
        if (failover_mode_ != "galera" && failover_mode_ != "replication") {
          throw std::runtime_error("--failover-mode: '" + value +
                                   "' is not 'galera' or 'replication'");
        }
      });
  arg_handler_.add_option(
      OptionNames({"--connect-timeout"}),
      "Timeout in seconds for connecting to the MariaDB server (default: " +
          std::to_string(MySQLSession::kDefaultConnectTimeout) + ").",
      CmdOptionValueReq::required, "seconds",
      [this](const std::string &value) {
        connect_timeout_ = mysql_harness::option_as_uint<uint16_t>(
            value, "--connect-timeout", 1);
      });
  arg_handler_.add_option(
      OptionNames({"--read-timeout"}),
      "Timeout in seconds for reading from the MariaDB server (default: " +
          std::to_string(MySQLSession::kDefaultReadTimeout) + ").",
      CmdOptionValueReq::required, "seconds",
      [this](const std::string &value) {
        read_timeout_ = mysql_harness::option_as_uint<uint16_t>(
            value, "--read-timeout", 1);
      });

  // TLS to the MariaDB server: used for the setup connection and written to
  // the configuration as the ssl_* options of [mariadb_rest_service]
  const std::vector<std::tuple<std::string, std::string, std::string>>
      ssl_options{
          {"--ssl-mode", "mode",
           "TLS mode: DISABLED, PREFERRED (default), REQUIRED, VERIFY_CA, "
           "VERIFY_IDENTITY."},
          {"--ssl-ca", "path", "CA certificate file to verify the server."},
          {"--ssl-capath", "path",
           "Directory of CA certificates to verify the server."},
          {"--ssl-crl", "path", "Certificate revocation list file."},
          {"--ssl-crlpath", "path",
           "Directory of certificate revocation lists."},
          {"--ssl-cipher", "ciphers", "TLS ciphers (TLSv1.2 and earlier)."},
          {"--tls-version", "versions",
           "Comma-separated TLS versions, e.g. TLSv1.2,TLSv1.3."},
      };
  for (const auto &[option, metavar, description] : ssl_options) {
    // --ssl-mode -> ssl_mode, --tls-version -> tls_version
    std::string config_option = option.substr(2);
    std::replace(config_option.begin(), config_option.end(), '-', '_');
    arg_handler_.add_option(
        OptionNames({option}), description, CmdOptionValueReq::required,
        metavar, [this, option, config_option](const std::string &value) {
          if (value.empty()) {
            throw std::runtime_error("Value for " + option +
                                     " can't be empty");
          }
          if (option == "--ssl-mode") {
            // throws std::logic_error on invalid value
            try {
              MySQLSession::parse_ssl_mode(value);
            } catch (const std::logic_error &) {
              throw std::runtime_error(
                  "Invalid value for --ssl-mode: '" + value +
                  "', expected DISABLED, PREFERRED, REQUIRED, VERIFY_CA or "
                  "VERIFY_IDENTITY");
            }
          }
          ssl_options_[config_option] = value;
        });
  }

  arg_handler_.add_option(
      OptionNames({"--metadata-schema"}),
      "Name of the REST metadata schema on the server "
      "(<prefix>mariadb_rest_service<postfix>); the roles follow it. "
      "Default: mariadb_rest_service.",
      CmdOptionValueReq::required, "schema", [](const std::string &value) {
        try {
          mrs::database::set_metadata_schema(value);
        } catch (const std::invalid_argument &e) {
          throw std::runtime_error("Value for --metadata-schema: "s +
                                   e.what());
        }
      });
  arg_handler_.add_option(
      OptionNames({"--metadata-account"}),
      "MariaDB account (user name) the REST service uses to read its metadata; the password "
      "is prompted for. Created if it doesn't exist. Default: a generated "
      "account.",
      CmdOptionValueReq::required, "username",
      [this](const std::string &value) {
        if (value.empty()) {
          throw std::runtime_error(
              "Value for --metadata-account can't be empty");
        }
        metadata_account_.user = value;
      });
  arg_handler_.add_option(
      OptionNames({"--data-account"}),
      "MariaDB account (user name) the REST service uses to access the data it serves; the "
      "password is prompted for. Created if it doesn't exist. Default: the "
      "metadata account.",
      CmdOptionValueReq::required, "username",
      [this](const std::string &value) {
        if (value.empty()) {
          throw std::runtime_error("Value for --data-account can't be empty");
        }
        data_account_.user = value;
      });
  arg_handler_.add_option(
      OptionNames({"--jwt-secret"}),
      "Secret for signing JSON Web Tokens; must be the same for all instances "
      "serving the same REST metadata. Prompted for if not given.",
      CmdOptionValueReq::required, "secret", [this](const std::string &value) {
        if (value.empty()) {
          throw std::runtime_error("Value for --jwt-secret can't be empty");
        }
        jwt_secret_ = value;
      });
  arg_handler_.add_option(
      OptionNames({"--developer"}),
      "Also serve the services in development by this developer.",
      CmdOptionValueReq::required, "developer",
      [this](const std::string &value) {
        if (value.empty()) {
          throw std::runtime_error("Value for --developer can't be empty");
        }
        developer_ = value;
      });
  arg_handler_.add_option(
      OptionNames({"--developer-debug-port"}),
      "TCP port of a debug server for the REST endpoints of MRS scripts (needs "
      "--developer).",
      CmdOptionValueReq::required, "port", [this](const std::string &value) {
        mysql_harness::option_as_uint<uint16_t>(value, "--developer-debug-port",
                                                1);
        developer_debug_port_ = value;
      });
  arg_handler_.add_option(
      OptionNames({"--conf-set-option"}),
      "Set an option in the generated configuration, e.g. "
      "--conf-set-option=http_server.port=8080. Can be repeated.",
      CmdOptionValueReq::required, "section.option=value",
      [this](const std::string &value) { conf_set_options_.push_back(value); });
  arg_handler_.add_option(
      OptionNames({"--master-key-reader"}),
      "Command that prints the keyring's master key, instead of a master key "
      "file in the directory.",
      CmdOptionValueReq::required, "command",
      [this](const std::string &value) {
        keyring_info_.set_master_key_reader(value);
      });
  arg_handler_.add_option(
      OptionNames({"--master-key-writer"}),
      "Command that stores the keyring's master key (read from stdin); "
      "used with --master-key-reader.",
      CmdOptionValueReq::required, "command",
      [this](const std::string &value) {
        keyring_info_.set_master_key_writer(value);
      });

  arg_handler_.add_option(
      OptionNames({"-V", "--version"}), "Display version information and exit.",
      CmdOptionValueReq::none, "", [this](const std::string &) {
        out_stream_ << get_version_line() << "\n";
        showing_info_ = true;
      });
  arg_handler_.add_option(OptionNames({"-?", "--help"}),
                          "Display this help and exit.",
                          CmdOptionValueReq::none, "",
                          [this](const std::string &) {
                            show_help();
                            showing_info_ = true;
                          });
}

void MrsdSetup::show_help() {
  out_stream_ << get_version_line() << "\n"
              << MRSD_WELCOME_COPYRIGHT_NOTICE("2015") << "\n\n";

  out_stream_ << Vt100::render(Vt100::Render::Bold) << "# Usage"
              << Vt100::render(Vt100::Render::Normal) << "\n\n";
  out_stream_ << MRSD_PROGRAM_NAME
      " --setup [<user>[:<password>]@]<host>[:<port>] [-d <directory>] "
      "[options]\n\n"
      "Prepares a deployment directory for the MariaDB REST Service of the "
      "given\nMariaDB server, which must have the REST metadata schema. The "
      "account in the\nURI (default: root) needs to create accounts, grant "
      "the REST service roles and\nwrite the REST metadata. Its password is prompted "
      "for if not in the URI.\n\n";

  out_stream_ << Vt100::render(Vt100::Render::Bold) << "# Options"
              << Vt100::render(Vt100::Render::Normal) << "\n\n";
  for (const auto &line :
       arg_handler_.option_descriptions(kHelpScreenWidth, kHelpScreenIndent)) {
    out_stream_ << line << "\n";
  }

  out_stream_ << "\n"
              << Vt100::render(Vt100::Render::Bold) << "# Examples"
              << Vt100::render(Vt100::Render::Normal) << "\n\n"
              << "    " MRSD_PROGRAM_NAME
                 " --setup admin@db1.example.com:3306 -d /srv/mrsd\n"
              << "    /srv/mrsd/" << IF_WIN("start.ps1", "start.sh") << "\n";
}

void MrsdSetup::init(const std::string &program_name,
                     const std::vector<std::string> &arguments) {
  program_path_ = mysqlrouter::find_full_executable_path(program_name);

  std::vector<std::string> args = arguments;
  if (!args.empty() && !args[0].empty() && args[0][0] != '-') {
    server_uri_ = args[0];
    args.erase(args.begin());
  }

  prepare_command_options();
  try {
    arg_handler_.process(args);
  } catch (const std::invalid_argument &e) {
    throw std::runtime_error(e.what());
  }
  if (showing_info_) return;

  if (server_uri_.empty()) {
    throw std::runtime_error(
        "--setup needs the URI of the MariaDB server as its first argument: "
        "--setup [<user>[:<password>]@]<host>[:<port>]");
  }
#ifndef _WIN32
  if (!user_.empty()) {
    // throws std::runtime_error if the user doesn't exist or we aren't root
    mysqlrouter::check_user(user_, true,
                            mysqlrouter::SysUserOperations::instance());
  } else if (directory_.empty() && ::geteuid() == 0) {
    throw std::runtime_error(
        "set up as root without --user: the files would only be readable by "
        "root; use --user <account that runs " MRSD_PROGRAM_NAME ">");
  }
#endif
  if (!developer_debug_port_.empty() && developer_.empty()) {
    throw std::runtime_error("--developer-debug-port needs --developer");
  }
  if (!failover_mode_.empty() && failover_nodes_.empty()) {
    throw std::runtime_error("--failover-mode needs --failover-nodes");
  }
  if (keyring_info_.get_master_key_reader().empty() !=
      keyring_info_.get_master_key_writer().empty()) {
    throw std::runtime_error(
        "--master-key-reader and --master-key-writer must be used together");
  }

  config_cmdln_options_ = get_config_cmdln_options();
  parse_server_uri(server_uri_);
}

void MrsdSetup::parse_server_uri(const std::string &server_uri) {
  const std::string default_scheme = "mysql://";
  const std::string uri =
      server_uri.starts_with(default_scheme) ? server_uri
                                             : default_scheme + server_uri;
  try {
    // no rootless URIs: they collide with the scheme-less user:pw@host form
    target_uri_ = mysqlrouter::URIParser::parse(uri, false);
  } catch (const mysqlrouter::URIError &e) {
    throw std::runtime_error("Invalid server URI '" + server_uri +
                             "': " + e.what());
  }

  if (!target_uri_.fragment.empty() || !target_uri_.query.empty() ||
      !target_uri_.path.empty()) {
    throw std::runtime_error("Invalid server URI '" + server_uri +
                             "': expected [<user>[:<password>]@]<host>[:<port>]");
  }
  if (!socket_.empty() && target_uri_.host != "localhost") {
    throw std::runtime_error(
        "--socket needs 'localhost' as the host of the server URI, not '" +
        target_uri_.host + "'");
  }
  if (target_uri_.username.empty()) target_uri_.username = "root";
  if (target_uri_.port == 0) target_uri_.port = collector::kDefaultServerPort;
}

std::map<std::string, std::string> MrsdSetup::get_config_cmdln_options()
    const {
  std::map<std::string, std::string> result;

  for (const auto &option : conf_set_options_) {
    const auto invalid = [&option](const std::string &why) {
      return std::runtime_error("--conf-set-option: invalid option '" +
                                option + "': " + why);
    };

    const auto eq_pos = option.find('=');
    if (eq_pos == std::string::npos) {
      throw invalid("expected section.option_name=value");
    }
    std::string option_id = option.substr(0, eq_pos);
    const std::string option_value = option.substr(eq_pos + 1);

    const auto dot = option_id.find('.');
    if (dot == std::string::npos) {
      throw invalid("expected section.option_name=value");
    }

    const std::string section_name = option_id.substr(0, dot);
    const auto colon = section_name.find(':');
    bool section_name_valid;
    if (colon != std::string::npos) {
      std::string section = section_name.substr(0, colon);
      section_name_valid = is_valid_conf_ident(section) &&
                           is_valid_conf_ident(section_name.substr(colon + 1));
      std::transform(section.begin(), section.end(), section.begin(),
                     ::tolower);
      if (section == "default") {
        throw invalid("the DEFAULT section can't have a key");
      }
    } else {
      section_name_valid = is_valid_conf_ident(section_name);
    }
    if (!section_name_valid) throw invalid("invalid section name");

    if (!is_valid_conf_ident(option_id.substr(dot + 1))) {
      throw invalid("invalid option name");
    }

    std::transform(option_id.begin(), option_id.end(), option_id.begin(),
                   ::tolower);
    if (option_id.starts_with(kConfigMrsSection + "."s)) {
      throw invalid("[mariadb_rest_service] is configured by --setup's own "
                    "options");
    }
    if (!result.emplace(option_id, option_value).second) {
      throw invalid("duplicate value for '" + option_id + "'");
    }
  }

  return result;
}

std::string MrsdSetup::get_cmdln_option(
    const std::string &key, const std::string &default_value) const {
  const auto it = config_cmdln_options_.find(key);
  return it == config_cmdln_options_.end() ? default_value : it->second;
}

uint16_t MrsdSetup::http_port() const {
  const auto port = get_cmdln_option("http_server.port");
  if (port.empty()) return kDefaultSetupHttpPort;

  return mysql_harness::option_as_uint<uint16_t>(port, "http_server.port", 1);
}

bool MrsdSetup::http_ssl() const {
  return !is_false(get_cmdln_option("http_server.ssl", "1"));
}

std::string MrsdSetup::router_name() const {
  // the name the MRS plugin computes at runtime from the configuration
  std::stringstream ss;
  ss << "[DEFAULT]\n";
  if (!name_.empty()) ss << "name=" << name_ << "\n";
  ss << "[http_server]\nport=" << http_port() << "\n";

  mysql_harness::Config config{mysql_harness::Config::allow_keys};
  config.read(ss);

  const auto name = get_configured_router_name(config, kDefaultHttpPort);
  return name ? *name
              : std::string{kHostOnResolveFailed} + ":" +
                    std::to_string(http_port());
}

std::string MrsdSetup::mysql_destination() const {
  if (!socket_.empty()) return "local:" + socket_;

  const bool is_ipv6 = target_uri_.host.find(':') != std::string::npos;
  return (is_ipv6 ? "[" + target_uri_.host + "]" : target_uri_.host) + ":" +
         std::to_string(target_uri_.port);
}

std::string MrsdSetup::mysql_destinations() const {
  auto result = mysql_destination();
  for (const auto &node : failover_nodes_) result += "," + node.str();
  return result;
}

std::unique_ptr<MySQLSession> MrsdSetup::open_session(
    const std::string &host, uint16_t port, const std::string &socket) {
  auto session = std::make_unique<MySQLSession>();

  const auto ssl_option = [this](const std::string &name) {
    const auto it = ssl_options_.find(name);
    return it == ssl_options_.end() ? std::string{} : it->second;
  };
  const std::string ssl_mode = ssl_option("ssl_mode");

  session->set_ssl_options(
      MySQLSession::parse_ssl_mode(
          ssl_mode.empty() ? MySQLSession::kSslModePreferred : ssl_mode),
      ssl_option("tls_version"), ssl_option("ssl_cipher"), ssl_option("ssl_ca"),
      ssl_option("ssl_capath"), ssl_option("ssl_crl"),
      ssl_option("ssl_crlpath"));
  session->connect(host, port, target_uri_.username, target_uri_.password,
                   socket, "", connect_timeout_, read_timeout_);
  return session;
}

void MrsdSetup::connect() {
  if (target_uri_.password.empty()) {
    target_uri_.password = mysqlrouter::prompt_password(
        "Please enter the MariaDB password for " + target_uri_.username);
  }

  try {
    mysql_ = open_session(target_uri_.host, target_uri_.port, socket_);
  } catch (const MySQLSession::Error &e) {
    throw std::runtime_error("Unable to connect to the MariaDB server at '" +
                             mysql_destination() + "': " + e.what());
  }

  accounts_cleaner_.set_session(mysql_.get());
}

namespace {

std::runtime_error refused_node(const std::string &node,
                                const std::string &why) {
  return std::runtime_error("--failover-nodes: the node '" + node +
                            "' can't be used: " + why);
}

}  // namespace

void MrsdSetup::check_failover_nodes() {
  // as the daemon will see the nodes: the same statements and the same rules
  const bool wsrep_on = collector::is_wsrep_on(mysql_.get());
  if (failover_mode_.empty()) {
    failover_mode_ = wsrep_on ? "galera" : "replication";
    out_stream_ << "  " << mysql_destination()
                << (wsrep_on ? " is a node of a Galera Cluster"
                             : " is not a Galera node: a primary with replicas")
                << " (failover_mode=" << failover_mode_ << ")\n";
  }
  const bool galera = failover_mode_ == "galera";
  if (galera && !wsrep_on)
    throw refused_node(mysql_destination(),
                       "--failover-mode=galera, and it is not a node of a "
                       "Galera Cluster (wsrep_on is OFF)");
  if (galera)
    check_galera_nodes();
  else
    check_replication_nodes();
}

template <class Status>
Status MrsdSetup::status_of(const mysql_harness::TcpDestination &node) {
  try {
    return Status::query(open_session(node.hostname(), node.port(), "").get());
  } catch (const MySQLSession::Error &e) {
    throw refused_node(node.str(), e.what());
  }
}

void MrsdSetup::check_galera_nodes() {
  using collector::GaleraNodeStatus;
  const auto server = GaleraNodeStatus::query(mysql_.get());
  if (const auto reason = server.unusable_reason(); !reason.empty())
    throw refused_node(mysql_destination(), reason);

  for (const auto &node : failover_nodes_) {
    const auto status = status_of<GaleraNodeStatus>(node);
    if (const auto reason = status.unusable_reason(); !reason.empty())
      throw refused_node(node.str(), reason);
    if (status.cluster_uuid != server.cluster_uuid) {
      throw refused_node(node.str(), "it is not in the Galera Cluster of '" +
                                         mysql_destination() + "'");
    }
  }
}

void MrsdSetup::check_replication_nodes() {
  using collector::ReplicationNodeStatus;
  // the setup writes to the server: it is the primary
  const auto server = ReplicationNodeStatus::query(mysql_.get());
  if (!server.is_primary())
    throw refused_node(mysql_destination(),
                       server.is_replica()
                           ? "it is a replica: give the primary as the server"
                           : "it is read-only");
  // what the daemon will say in its log; the nodes are used all the same
  const auto warn = [this](const std::string &node,
                           const ReplicationNodeStatus &status) {
    // every server named here may become the primary
    if (const auto warning = status.settings_warning(true); !warning.empty())
      out_stream_ << "  Warning: " << node << ": " << warning << "\n";
  };
  warn(mysql_destination(), server);

  for (const auto &node : failover_nodes_) {
    const auto status = status_of<ReplicationNodeStatus>(node);
    // which server it replicates from takes a privilege to ask; that it is
    // none at all shows
    if (status.is_primary())
      throw refused_node(node.str(),
                         "it is not read-only and replicates from nobody: a "
                         "second primary, not a replica of '" +
                             mysql_destination() + "'");
    if (!status.is_replica())
      throw refused_node(node.str(), "its replication is not running");
    warn(node.str(), status);
  }
}

void MrsdSetup::check_mrs_metadata() {
  mrs::database::MrsSchemaVersion version;
  try {
    version = mrs::database::QueryVersion().query_version(mysql_.get());
  } catch (const MySQLSession::Error &e) {
    if (e.code() == ER_BAD_DB_ERROR) {
      throw std::runtime_error(
          "The REST metadata schema (" + mrs::database::metadata_schema() +
          ") was not found on the MariaDB server. Create it first with "
          "MariaDB Shell (\\sql CONFIGURE REST METADATA).");
    }
    throw std::runtime_error("Could not read the REST metadata version: "s +
                             e.what());
  }

  // the version the MRS plugin accepts at runtime
  if (!version.is_compatible({mrs::database::kCurrentMrsMetadataVersion})) {
    throw std::runtime_error(
        mrs::database::unsupported_metadata_version_message(version));
  }

  check_version_compatibility(mysql_.get());
}

void MrsdSetup::prepare_directory() {
  Path path(directory_);
  const bool new_directory = !path.exists();
  if (new_directory) {
    make_directory(directory_, auto_cleaner_, true);
  } else if (!path.is_directory()) {
    throw std::runtime_error("'" + directory_ + "' is not a directory");
  }

  path = path.real_path();
  directory_ = path.str();
  config_path_ = path.join(kConfigFileName).str();

  if (Path(config_path_).exists()) {
    if (!force_) {
      throw std::runtime_error("'" + directory_ + "' already contains " +
                               kConfigFileName +
                               "; use --force to overwrite it");
    }
    load_existing_deployment();
  } else if (!new_directory && !mysql_harness::Directory(path).is_empty()) {
    throw std::runtime_error("Directory '" + directory_ +
                             "' already contains files");
  }

  logdir_ = path.join("log").str();
  rundir_ = path.join("run").str();
  datadir_ = path.join("data").str();
  for (const auto &dir : {logdir_, rundir_, datadir_}) {
    make_directory(dir, auto_cleaner_, !new_directory);
  }
  created_paths_.insert(created_paths_.end(),
                        {directory_, logdir_, rundir_, datadir_});

  keyring_info_.set_keyring_file(Path(datadir_).join(kKeyringFileName).str());
  if (keyring_info_.get_master_key_reader().empty()) {
    keyring_info_.set_master_key_file(path.join(kMasterKeyFileName).str());
  }
}

void MrsdSetup::prepare_system_paths() {
  const auto defaults =
      mysqlrouter::get_default_paths(Path(program_path_).dirname());
  const auto folder = [&defaults](std::string_view name) {
    const auto it = defaults.find(std::string(name));
    if (it == defaults.end() || it->second.empty()) {
      throw std::runtime_error("no default " + std::string(name) +
                               "; use -d <directory>");
    }
    return it->second;
  };
  namespace opt = mysql_harness::loader::options;
  const std::string config_dir = folder(opt::kConfigFolder);
  logdir_ = folder(opt::kLoggingFolder);
  rundir_ = folder(opt::kRuntimeFolder);
  datadir_ = folder(opt::kDataFolder);

  config_path_ = Path(config_dir).join(kConfigFileName).str();
  if (Path(config_path_).exists()) {
    if (!force_) {
      throw std::runtime_error(config_path_ +
                               " exists already; use --force to overwrite it");
    }
    load_existing_deployment();
  }

  for (const auto &dir : {config_dir, logdir_, rundir_, datadir_}) {
    if (Path(dir).exists()) continue;
    const int err = mysql_harness::mkdir(dir, 0755, true);
    if (err != 0) {
      throw std::system_error(std::error_code{err, std::generic_category()},
                              "Could not create directory '" + dir + "'");
    }
    auto_cleaner_.add_directory_delete(dir, true);
  }
  created_paths_.insert(created_paths_.end(), {logdir_, rundir_, datadir_});

  keyring_info_.set_keyring_file(Path(datadir_).join(kKeyringFileName).str());
  if (keyring_info_.get_master_key_reader().empty()) {
    keyring_info_.set_master_key_file(
        Path(config_dir).join(kMasterKeyFileName).str());
  }
}

void MrsdSetup::set_owner() {
#ifndef _WIN32
  if (user_.empty()) return;

  auto *sys_user_operations = mysqlrouter::SysUserOperations::instance();
  auto *user_info = mysqlrouter::check_user(user_, true, sys_user_operations);
  for (const auto &path : created_paths_) {
    mysqlrouter::set_owner_if_file_exists(path, user_, user_info,
                                          sys_user_operations);
  }
#endif
}

/**
 * Takes over the MRS accounts and the JWT secret of the deployment that
 * --force overwrites, unless given on the command line, so that a re-run
 * doesn't leave unused accounts behind.
 */
void MrsdSetup::load_existing_deployment() {
  mysql_harness::Config config{mysql_harness::Config::allow_keys};
  try {
    config.read(config_path_);
  } catch (const std::exception &e) {
    out_stream_ << "- Ignoring the existing configuration: " << e.what()
                << "\n";
    return;
  }

  const auto &defaults = config.get_default_section();
  // restd: a deployment written before the rename has [mysql_rest_service]
  const char *mrs_section = config.has(kConfigMrsSection)
                                ? kConfigMrsSection
                                : "mysql_rest_service";
  if (!config.has(mrs_section) || !defaults.has("keyring_path") ||
      !defaults.has("master_key_path")) {
    return;
  }
  const auto &mrs = config.get(mrs_section, "");
  const auto option = [&mrs](const char *name) {
    return mrs.has(name) ? mrs.get(name) : std::string{};
  };
  // restd: a deployment written before the rename has the mysql_ names
  const std::string metadata_user = mrs.has("metadata_user")
                                        ? mrs.get("metadata_user")
                                        : option("mysql_user");
  const std::string data_user = mrs.has("data_user")
                                    ? mrs.get("data_user")
                                    : option("mysql_user_data_access");

  try {
    mysql_harness::init_keyring(defaults.get("keyring_path"),
                                defaults.get("master_key_path"), false);
    auto *keyring = mysql_harness::get_keyring();

    if (metadata_account_.user.empty() && !metadata_user.empty()) {
      metadata_account_ = {metadata_user,
                           keyring->fetch(metadata_user,
                                          kKeyringAttributePassword)};
      reuse_metadata_account_ = true;
    }
    if (data_account_.user.empty() && !data_user.empty() &&
        data_user != metadata_account_.user) {
      data_account_ = {data_user,
                       keyring->fetch(data_user, kKeyringAttributePassword)};
      reuse_data_account_ = true;
    }
    if (jwt_secret_.empty()) {
      try {
        jwt_secret_ = keyring->fetch("rest-user", "jwt_secret");
      } catch (const std::out_of_range &) {
      }
    }
  } catch (const std::exception &e) {
    out_stream_ << "- Could not read the existing keyring (" << e.what()
                << "), new accounts are created\n";
    if (reuse_metadata_account_) metadata_account_ = {};
    if (reuse_data_account_) data_account_ = {};
    reuse_metadata_account_ = reuse_data_account_ = false;
  }
  mysql_harness::reset_keyring();

  if (reuse_metadata_account_) {
    out_stream_ << "- Reusing the account(s) of the existing configuration\n";
  }
}

std::string MrsdSetup::register_instance() {
  std::string report_host = report_host_;
  if (report_host.empty()) {
    try {
      report_host = mysql_harness::SocketOperations::instance()
                        ->get_local_hostname();
    } catch (
        const mysql_harness::SocketOperations::LocalHostnameResolutionError &) {
      out_stream_ << "Could not determine the host name to store in the "
                     "metadata, storing '"
                  << kHostOnResolveFailed
                  << "'. --report-host sets it explicitly.\n";
      report_host = kHostOnResolveFailed;
    }
  }

  const std::string name = router_name();
  mysql_->execute(
      mrs::database::metadata_sql(
          "INSERT INTO mariadb_rest_service.rest_daemon"
          " (name, address, product_name, version, attributes, options)"
          " VALUES (") +
      mysql_->quote(name) + ", " + mysql_->quote(report_host) + ", " +
      mysql_->quote(MYSQL_ROUTER_PACKAGE_NAME) + ", " +
      mysql_->quote(MYSQL_ROUTER_VERSION) +
      ", '{}', '{}') ON DUPLICATE KEY UPDATE version=" +
      mysql_->quote(MYSQL_ROUTER_VERSION) +
      ", name=" + mysql_->quote(name) + ", last_check_in=NOW()");

  // id of the row just inserted or updated
  const auto row = mysql_->query_one(
      mrs::database::metadata_sql(
          "SELECT id FROM mariadb_rest_service.rest_daemon WHERE name = ") +
      mysql_->quote(name) + " AND address = " + mysql_->quote(report_host));
  // the UUID the server generated (`UUID_v7()`), as text
  if (row && (*row)[0]) return std::string((*row)[0]);
  throw std::runtime_error(
      "Could not determine the id of this instance in the REST metadata");
}

void MrsdSetup::store_developer(const std::string &rest_daemon_id) {
  std::string sql = mrs::database::metadata_sql(
      "UPDATE mariadb_rest_service.rest_daemon SET attributes=");
  if (developer_.empty()) {
    sql += "JSON_REMOVE(attributes, '$.developer')";
  } else {
    sql +=
        "JSON_SET(attributes, '$.developer'," + mysql_->quote(developer_) + ")";
  }
  sql += " WHERE id = " + mysql_->quote(rest_daemon_id);
  mysql_->execute(sql);
}

void MrsdSetup::store_account_metadata(const std::string &rest_daemon_id,
                                       const std::string &key,
                                       const std::string &user) {
  mysql_->execute(
      mrs::database::metadata_sql(
          "UPDATE mariadb_rest_service.rest_daemon SET attributes = "
          "JSON_MERGE_PRESERVE(attributes, JSON_OBJECT(") +
      mysql_->quote(key) + ", JSON_ARRAY(" + mysql_->quote(user + "@%") +
      "))) WHERE id = " + mysql_->quote(rest_daemon_id));
}

void MrsdSetup::create_accounts(const std::string &rest_daemon_id) {
  bool password_change_ok = false;
  bool autogenerated = false;
  if (reuse_metadata_account_) {
    // password from the existing keyring
  } else if (metadata_account_.user.empty()) {
    // mariadb-restd -> mariadb_restd_<random>
    std::string prefix = MRSD_PROGRAM_NAME;
    std::replace(prefix.begin(), prefix.end(), '-', '_');
    metadata_account_.user = generate_username(prefix);
    password_change_ok = true;
    autogenerated = true;
  } else {
    metadata_account_.pass = mysqlrouter::prompt_password(
        "Please enter the MariaDB password for the REST metadata account " +
        metadata_account_.user);
  }

  const bool separate_data_account =
      !data_account_.user.empty() &&
      data_account_.user != metadata_account_.user;
  if (separate_data_account && !reuse_data_account_) {
    data_account_.pass = mysqlrouter::prompt_password(
        "Please enter the MariaDB password for the REST data account " +
        data_account_.user);
  } else {
    data_account_ = metadata_account_;
  }

  try {
    BootstrapMySQLAccount accounts{mysql_.get(), accounts_cleaner_};

    UserOptions user_options;
    user_options.account_create = "if-not-exists";
    user_options.autogenerated = autogenerated;
    user_options.grant_role = {mrs::database::metadata_role("meta_provider")};
    if (!separate_data_account) {
      user_options.grant_role.push_back(
          mrs::database::metadata_role("data_provider"));
    }

    metadata_account_.pass = accounts.create_router_accounts(
        user_options, {"%"}, metadata_account_.user, metadata_account_.pass,
        password_change_ok);
    store_account_metadata(rest_daemon_id, "mrs_metadata_accounts",
                           metadata_account_.user);

    if (separate_data_account) {
      user_options.autogenerated = false;
      user_options.grant_role = {mrs::database::metadata_role("data_provider")};
      data_account_.pass = accounts.create_router_accounts(
          user_options, {"%"}, data_account_.user, data_account_.pass, false);
      store_account_metadata(rest_daemon_id, "mrs_data_accounts",
                             data_account_.user);
    } else {
      data_account_ = metadata_account_;
    }
  } catch (const MySQLSession::Error &e) {
    throw std::runtime_error("Creating the REST service accounts failed: "s + e.what());
  }
}

bool MrsdSetup::prepare_tls_certificates() {
  // only if the HTTPS server uses the default certificate
  if (!http_ssl() || !get_cmdln_option("http_server.ssl_cert").empty() ||
      !get_cmdln_option("http_server.ssl_key").empty()) {
    return false;
  }

  const Path data(datadir_);
  const Path ca_key = data.join(kCaKeyFileName);
  const Path ca_cert = data.join(kCaCertFileName);
  const Path router_key = data.join(kRouterKeyFileName);
  const Path router_cert = data.join(kRouterCertFileName);

  CertificateHandler cert_handler{ca_key, ca_cert, router_key, router_cert};
  for (const auto &file : {ca_key, ca_cert, router_key, router_cert}) {
    created_paths_.push_back(file.str());
  }
  if (cert_handler.router_cert_files_exists()) {
    out_stream_ << "- Using the existing TLS certificate in '" << datadir_
                << "'\n";
    return true;
  }
  if (!cert_handler.no_cert_files_exists()) {
    throw std::runtime_error(
        "Incomplete TLS certificate files in '" + datadir_ + "': " +
        kRouterKeyFileName + " and " + kRouterCertFileName +
        " are both needed. Provide them or remove the existing ones.");
  }

  out_stream_ << "- Creating a self-signed TLS certificate for the HTTPS "
                 "server\n";
  for (const auto &file : {ca_key, ca_cert, router_key, router_cert}) {
    auto_cleaner_.add_file_delete(file.str());
  }
  const auto res = cert_handler.create();
  if (!res) {
    throw std::runtime_error("Creating the TLS certificate failed: " +
                             res.error().message());
  }
  for (const auto &file : {ca_key, ca_cert, router_key, router_cert}) {
    make_private(file.str(), false);
  }
  return true;
}

void MrsdSetup::store_secrets_in_keyring(const std::string &rest_daemon_id) {
  while (jwt_secret_.empty()) {
    out_stream_
        << "\nPlease enter a secret for signing JSON Web Tokens (JWT).\n"
           "All instances serving the same REST metadata must use the same "
           "secret;\nfor the first instance, enter a new random string.\n";
    jwt_secret_ = mysqlrouter::prompt_password("JWT secret");
    if (jwt_secret_.empty()) {
      out_stream_ << "The JWT secret can't be empty.\n";
    }
  }

  out_stream_ << "- Storing the account password(s) and the JWT secret in "
                 "the keyring\n";

  const auto &keyring_file = keyring_info_.get_keyring_file();
  if (Path(keyring_file).exists()) {
    auto_cleaner_.add_file_revert(keyring_file);
  } else {
    auto_cleaner_.add_file_delete(keyring_file);
  }

  if (keyring_info_.use_master_key_external_facility()) {
    keyring_info_.add_rest_daemon_id_to_env(rest_daemon_id);
    if (!keyring_info_.read_master_key()) {
      throw std::runtime_error("Could not read the master key with " +
                               keyring_info_.get_master_key_reader());
    }
    if (keyring_info_.get_master_key().empty()) {
      keyring_info_.generate_master_key();
      if (!keyring_info_.write_master_key()) {
        throw std::runtime_error("Could not store the master key with " +
                                 keyring_info_.get_master_key_writer());
      }
    }
    mysql_harness::init_keyring_with_key(keyring_file,
                                         keyring_info_.get_master_key(), true);
  } else {
    const auto &master_key_file = keyring_info_.get_master_key_file();
    if (Path(master_key_file).exists()) {
      auto_cleaner_.add_file_revert(master_key_file);
    } else {
      auto_cleaner_.add_file_delete(master_key_file);
    }
    try {
      mysql_harness::init_keyring(keyring_file, master_key_file, true);
    } catch (const mysql_harness::invalid_master_keyfile &) {
      throw std::runtime_error("Invalid master key file " + master_key_file);
    }
  }

  auto *keyring = mysql_harness::get_keyring();
  keyring->store("rest-user", "jwt_secret", jwt_secret_);
  keyring->store(metadata_account_.user, kKeyringAttributePassword,
                 metadata_account_.pass);
  if (data_account_.user != metadata_account_.user) {
    keyring->store(data_account_.user, kKeyringAttributePassword,
                   data_account_.pass);
  }

  try {
    mysql_harness::flush_keyring();
  } catch (const std::exception &e) {
    throw std::runtime_error("Storing the keyring failed: "s + e.what());
  }
  mysql_harness::reset_keyring();
  created_paths_.insert(created_paths_.end(),
                        {keyring_file, keyring_info_.get_master_key_file()});
}

void MrsdSetup::write_config(const std::string &rest_daemon_id) {
  out_stream_ << "- Creating configuration " << config_path_ << "\n";

  const std::string tmp_path = config_path_ + ".tmp";
  auto_cleaner_.add_file_delete(tmp_path);
  {
    auto os = open_for_writing(tmp_path);
    const auto &cmdln = config_cmdln_options_;

    os << "# File automatically generated by " MRSD_PROGRAM_NAME " --setup\n";
    {
      mysql_harness::ConfigSectionPrinter section(os, cmdln, "DEFAULT");
      section.add_line("name", name_);
      section.add_line("logging_folder", logdir_);
      section.add_line("runtime_folder", rundir_);
      section.add_line("data_folder", datadir_);
      section.add_line("keyring_path", keyring_info_.get_keyring_file());
      section.add_line("master_key_path", keyring_info_.get_master_key_file());
      section.add_line("master_key_reader",
                       keyring_info_.get_master_key_reader());
      section.add_line("master_key_writer",
                       keyring_info_.get_master_key_writer());
      section.add_line("unknown_config_option", "error");
    }
    {
      mysql_harness::ConfigSectionPrinter section(os, cmdln, "logger");
      section.add_line("level", "info");
    }
    {
      mysql_harness::ConfigSectionPrinter section(os, cmdln, "http_server");
      section.add_line("port", std::to_string(kDefaultSetupHttpPort));
      section.add_line("ssl", "1");
      if (http_ssl()) {
        section.add_line("ssl_cert",
                         Path(datadir_).join(kRouterCertFileName).str());
        section.add_line("ssl_key",
                         Path(datadir_).join(kRouterKeyFileName).str());
      }
    }
    {
      // set by --setup's own options only (the printer keeps a reference)
      const std::map<std::string, std::string> no_overrides;
      mysql_harness::ConfigSectionPrinter section(os, no_overrides,
                                                  kConfigMrsSection);
      section.add_line("read_write_destinations", mysql_destinations());
      if (!failover_nodes_.empty()) {
        section.add_line("read_only_destinations", mysql_destinations());
        section.add_line("failover_mode", failover_mode_);
      }
      for (const auto &[option, value] : ssl_options_) {
        section.add_line(option, value);
      }
      section.add_line("metadata_user", metadata_account_.user);
      if (data_account_.user != metadata_account_.user) {
        section.add_line("data_user", data_account_.user);
      }
      section.add_line("rest_daemon_id", rest_daemon_id);
      if (mrs::database::metadata_schema() !=
          mrs::database::kMetadataSchemaBaseName) {
        section.add_line("metadata_schema", mrs::database::metadata_schema());
      }
      section.add_line("developer", developer_);
      section.add_line("developer_debug_port", developer_debug_port_);
    }
    mysql_harness::ConfigSectionPrinter::add_remaining_sections(os, cmdln);

    if (!os.flush()) {
      throw std::system_error(std::error_code{errno, std::generic_category()},
                              "Could not write '" + tmp_path + "'");
    }
  }

  const bool overwrite = Path(config_path_).exists();
  if (overwrite) {
    // restored if the setup fails later
    auto_cleaner_.add_file_revert(config_path_);

    const std::string backup = config_path_ + ".bak";
    mysql_harness::copy_file(config_path_, backup);
    make_private(backup, false);
    out_stream_ << "- Existing configuration backed up to " << backup << "\n";
  }

  auto rename_res =
      mysql_harness::rename_file(tmp_path.c_str(), config_path_.c_str());
  if (!rename_res) {
    throw std::system_error(rename_res.error(),
                            "Could not move '" + tmp_path + "' to '" +
                                config_path_ + "'");
  }
  if (!overwrite) auto_cleaner_.add_file_delete(config_path_);
  make_private(config_path_, true);
  created_paths_.push_back(config_path_);
}

void MrsdSetup::write_scripts() {
  const std::string pid_file = Path(rundir_).join(kPidFileName).str();

#ifdef _WIN32
  {
    const std::string script = Path(directory_).join("start.ps1").str();
    auto_cleaner_.add_file_delete(script);
    created_paths_.push_back(script);
    auto os = open_for_writing(script);
    os << "[Environment]::SetEnvironmentVariable(\"MARIADB_RESTD_PID\", \""
       << pid_file << "\", \"Process\")\n"
       << "Start-Process \"" << program_path_ << "\" -ArgumentList \"-c\", '\""
       << config_path_ << "\"' -NoNewWindow\n";
  }
  {
    const std::string script = Path(directory_).join("stop.ps1").str();
    auto_cleaner_.add_file_delete(script);
    created_paths_.push_back(script);
    auto os = open_for_writing(script);
    os << "$filename = \"" << pid_file << "\"\n"
       << "If (Test-Path $filename) {\n"
       << "  $mypid = [IO.File]::ReadAllText($filename)\n"
       << "  Stop-Process -Id $mypid\n"
       << "  [IO.File]::Delete($filename)\n"
       << "} else { Write-Host \"" MRSD_PROGRAM_NAME " is not running\" }\n";
  }
#else
  const auto write_script = [this](const std::string &name,
                                   const std::string &body) {
    const std::string script = Path(directory_).join(name).str();
    auto_cleaner_.add_file_delete(script);
    created_paths_.push_back(script);
    {
      auto os = open_for_writing(script);
      os << "#!/bin/sh\n" << body;
    }
    if (::chmod(script.c_str(), S_IRWXU) != 0) {
      throw std::system_error(std::error_code{errno, std::generic_category()},
                              "Could not make '" + script + "' executable");
    }
  };

  write_script("start.sh", "MARIADB_RESTD_PID='" + pid_file + "' '" +
                               program_path_ +
                               "' -c '" + config_path_ + "' &\n");
  write_script("stop.sh", "if [ -f '" + pid_file + "' ]; then\n  kill -TERM " +
                              "\"$(cat '" + pid_file + "')\" && rm -f '" +
                              pid_file + "'\nfi\n");
#endif
}

void MrsdSetup::print_report() const {
  const std::string url = std::string(http_ssl() ? "https" : "http") + "://" +
                          (report_host_.empty() ? "localhost" : report_host_) +
                          ":" + std::to_string(http_port()) + "/<service>";

  out_stream_ << "\n"
              << Vt100::foreground(Vt100::Color::Green) << "# "
              << MRSD_PROGRAM_NAME << " '" << router_name()
              << "' configured for the MariaDB server at '"
              << mysql_destination() << "'"
              << Vt100::render(Vt100::Render::ForegroundDefault) << "\n\n"
              << "Start it with\n\n";
  if (!directory_.empty()) {
    out_stream_ << "    "
                << Path(directory_).join(IF_WIN("start.ps1", "start.sh")).str()
                << "\n\nor\n\n";
  } else if (Path("/usr/lib/systemd/system/" MRSD_PROGRAM_NAME ".service")
                 .exists() ||
             Path("/lib/systemd/system/" MRSD_PROGRAM_NAME ".service")
                 .exists()) {
    out_stream_ << "    systemctl start " MRSD_PROGRAM_NAME "\n\nor\n\n";
  }
  out_stream_ << "    " << program_path_ << " -c " << config_path_ << "\n\n"
              << "The MariaDB REST Service can then be reached at\n\n"
              << "    " << url << "\n";
}

void MrsdSetup::run() {
  if (showing_info_) return;

  // keeps the progress lines in order with the error messages on stderr
  out_stream_ << std::unitbuf;

  out_stream_ << Vt100::foreground(Vt100::Color::Yellow) << "# Setting up "
              << MRSD_PROGRAM_NAME
              << (directory_.empty() ? std::string(" in the default folders")
                                     : " in '" + directory_ + "'")
              << Vt100::render(Vt100::Render::ForegroundDefault) << "\n\n";

  connect();

  if (!failover_nodes_.empty()) {
    out_stream_ << "- Checking the failover nodes\n";
    check_failover_nodes();
  }

  out_stream_ << "- Checking the REST metadata\n";
  check_mrs_metadata();

  if (directory_.empty()) {
    prepare_system_paths();
  } else {
    prepare_directory();
  }

  out_stream_ << "- Registering the instance in the REST metadata\n";
  const auto rest_daemon_id = register_instance();
  store_developer(rest_daemon_id);

  out_stream_ << "- Creating the REST service account(s) if needed\n";
  create_accounts(rest_daemon_id);

  prepare_tls_certificates();
  store_secrets_in_keyring(rest_daemon_id);
  write_config(rest_daemon_id);
  if (!directory_.empty()) write_scripts();
  set_owner();

  // success: keep what was created
  auto_cleaner_.clear();
  accounts_cleaner_.clear();

  print_report();
}
