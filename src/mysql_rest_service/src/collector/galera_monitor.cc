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

#include "collector/galera_monitor.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#ifndef _WIN32
#include <strings.h>
#endif

#include "mysql/harness/logging/logging.h"
#include "mysqld_error.h"
#include "mysqlrouter/mysql_session.h"

#include "my_thread.h"  // NOLINT(build/include_subdir)

IMPORT_LOG_FUNCTIONS()

namespace collector {

namespace {

using mysqlrouter::MySQLSession;

// One statement for all a poll needs. A node outside the primary component
// answers it too, also with wsrep_reject_queries set (M6.0).
const char kStatusQuery[] =
    "SELECT VARIABLE_NAME, VARIABLE_VALUE"
    " FROM information_schema.GLOBAL_STATUS WHERE VARIABLE_NAME IN"
    " ('wsrep_cluster_status', 'wsrep_ready', 'wsrep_local_state',"
    " 'wsrep_cluster_state_uuid')"
    " UNION ALL SELECT 'read_only', @@GLOBAL.read_only"
    " UNION ALL SELECT 'wsrep_reject_queries', @@GLOBAL.wsrep_reject_queries";

#ifdef _WIN32
#define strcasecmp _stricmp
#endif

bool is_on(const char *value) {
  return strcmp(value, "ON") == 0 || strcmp(value, "1") == 0;
}

// read_only has more values than ON on newer servers (NO_LOCK,
// NO_LOCK_NO_ADMIN): all but OFF refuse writes
bool is_off(const char *value) {
  return strcmp(value, "OFF") == 0 || strcmp(value, "0") == 0;
}

class SessionProbe : public GaleraNodeProbe {
 public:
  SessionProbe(const GaleraMonitor::Node &node,
               const GaleraMonitor::Account &account,
               std::chrono::seconds check_timeout)
      : node_{node}, account_{account}, timeout_{check_timeout} {}

  GaleraNodeStatus check() override {
    GaleraNodeStatus status;
    try {
      if (!session_ || !session_->is_connected()) connect();
      status.reachable = true;
      session_->query(kStatusQuery, [&status](const MySQLSession::Row &row) {
        if (row.size() == 2 && row[0] && row[1]) set(&status, row[0], row[1]);
        return true;
      });
    } catch (const MySQLSession::Error &e) {
      // a server without wsrep support has no wsrep_reject_queries: it
      // answered, and is reported as "not a Galera node"
      if (e.code() != ER_UNKNOWN_SYSTEM_VARIABLE) {
        session_.reset();
        status.reachable = false;
        // the server's or the client library's text, without the statement
        // (a failed connect has no message of its own: what() ends in the
        // code already)
        if (e.message() == "<not set>")
          status.error = e.what();
        else
          status.error = e.message() + " (" + std::to_string(e.code()) + ")";
      }
    } catch (const std::exception &e) {
      session_.reset();
      status.reachable = false;
      status.error = e.what();
    }
    return status;
  }

 private:
  static void set(GaleraNodeStatus *status, const char *name,
                  const char *value) {
    // the names are upper case in GLOBAL_STATUS
    if (strcasecmp(name, "wsrep_cluster_status") == 0) {
      status->is_galera = true;
      status->cluster_status = value;
    } else if (strcasecmp(name, "wsrep_ready") == 0) {
      status->ready = is_on(value);
    } else if (strcasecmp(name, "wsrep_local_state") == 0) {
      status->local_state = atoi(value);
    } else if (strcasecmp(name, "wsrep_cluster_state_uuid") == 0) {
      status->cluster_uuid = value;
    } else if (strcasecmp(name, "read_only") == 0) {
      status->read_only = !is_off(value);
    } else if (strcasecmp(name, "wsrep_reject_queries") == 0) {
      status->reject_queries = value;
    }
  }

  void connect() {
    auto session = std::make_unique<MySQLSession>();
    const auto &ssl = account_.ssl;
    session->set_ssl_options(ssl.ssl_mode_, ssl.tls_version_, ssl.ssl_ciphers_,
                             ssl.ssl_ca_file_, ssl.ssl_ca_path_,
                             ssl.ssl_crl_file_, ssl.ssl_crl_path_);
    const int timeout = static_cast<int>(timeout_.count());
    if (node_.is_tcp()) {
      const auto &tcp = node_.as_tcp();
      session->connect(tcp.hostname(), tcp.port(), account_.user,
                       account_.password, "", "", timeout, timeout);
    } else {
      session->connect("", 0, account_.user, account_.password,
                       node_.as_local().path(), "", timeout, timeout);
    }
    session_ = std::move(session);
  }

  const GaleraMonitor::Node node_;
  const GaleraMonitor::Account account_;
  const std::chrono::seconds timeout_;
  std::unique_ptr<MySQLSession> session_;
};

}  // namespace

GaleraMonitor::ProbeFactory GaleraMonitor::session_probes(
    const Account &account, std::chrono::seconds check_timeout) {
  return [account, check_timeout](const Node &node) {
    return std::make_unique<SessionProbe>(node, account, check_timeout);
  };
}

GaleraMonitor::GaleraMonitor(const std::vector<Node> &read_write,
                             const std::vector<Node> &read_only,
                             const Options &options,
                             ProbeFactory probe_factory)
    : options_{options},
      selector_{read_write, read_only, options.failback_delay},
      nodes_{selector_.nodes()},
      check_requested_(nodes_.size(), false) {
  for (const auto &node : nodes_) probes_.push_back(probe_factory(node));
}

GaleraMonitor::~GaleraMonitor() { stop(); }

void GaleraMonitor::start() {
  std::lock_guard lock{mutex_};
  if (stopped_ || !threads_.empty()) return;
  for (size_t i = 0; i < nodes_.size(); ++i)
    threads_.emplace_back(&GaleraMonitor::run, this, i);
}

void GaleraMonitor::stop() {
  std::vector<std::thread> threads;
  {
    std::lock_guard lock{mutex_};
    stopped_ = true;
    threads.swap(threads_);
  }
  wake_.notify_all();
  changed_.notify_all();
  for (auto &thread : threads) thread.join();
}

void GaleraMonitor::reset() {
  std::lock_guard lock{mutex_};
  if (threads_.empty()) stopped_ = false;
}

void GaleraMonitor::run(size_t index) {
  my_thread_self_setname("Failover check");
  std::unique_lock lock{mutex_};
  while (!stopped_) {
    check_requested_[index] = false;
    lock.unlock();
    const auto status = probes_[index]->check();  // up to the check timeout
    lock.lock();
    if (stopped_) break;

    selector_.update(index, status, GaleraSelector::Clock::now());
    changed_.notify_all();
    wake_.wait_for(lock, options_.check_interval, [this, index] {
      return stopped_ || check_requested_[index];
    });
  }
}

std::shared_ptr<const GaleraMonitor::Snapshot> GaleraMonitor::snapshot()
    const {
  std::lock_guard lock{mutex_};
  return selector_.snapshot();
}

std::chrono::milliseconds GaleraMonitor::max_wait() const {
  return 2 * (options_.check_interval +
              std::chrono::milliseconds{options_.check_timeout});
}

std::shared_ptr<const GaleraMonitor::Snapshot> GaleraMonitor::wait_for(
    const std::function<bool(const Snapshot &)> &wanted) const {
  std::unique_lock lock{mutex_};
  changed_.wait_for(lock, max_wait(), [this, &wanted] {
    return stopped_ || wanted(*selector_.snapshot());
  });
  return selector_.snapshot();
}

void GaleraMonitor::check_now(const Node &node) {
  const auto it = std::find(nodes_.begin(), nodes_.end(), node);
  if (it == nodes_.end()) return;
  {
    std::lock_guard lock{mutex_};
    check_requested_[it - nodes_.begin()] = true;
  }
  wake_.notify_all();
}

}  // namespace collector
