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

class SessionProbe : public GaleraNodeProbe {
 public:
  SessionProbe(const GaleraMonitor::Node &node,
               const GaleraMonitor::Account &account,
               std::chrono::seconds check_timeout)
      : node_{node}, account_{account}, timeout_{check_timeout} {}

  GaleraNodeStatus check() override {
    try {
      if (!session_ || !session_->is_connected()) connect();
      return GaleraNodeStatus::query(session_.get());
    } catch (const std::exception &e) {
      session_.reset();
      GaleraNodeStatus status;
      status.error = e.what();
      // the server's or the client library's text, without the statement
      // (a failed connect has no message of its own: what() ends in the
      // code already)
      const auto *error = dynamic_cast<const MySQLSession::Error *>(&e);
      if (error && error->message() != "<not set>")
        status.error =
            error->message() + " (" + std::to_string(error->code()) + ")";
      return status;
    }
  }

 private:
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
                             const Options &options, ProbeFactory probe_factory)
    : options_{options},
      probe_factory_{std::move(probe_factory)},
      selector_{read_write, read_only, options.failback_delay,
                options.discover_nodes} {
  sync_watches();
}

GaleraMonitor::~GaleraMonitor() { stop(); }

void GaleraMonitor::sync_watches() {
  const auto nodes = selector_.nodes();
  const auto listed = [&nodes](const Node &node) {
    return std::find(nodes.begin(), nodes.end(), node) != nodes.end();
  };

  for (auto &watch : watches_) {
    if (!listed(watch->node)) watch->removed = true;
  }
  // a thread that has left its loop is joined at once; one that is still in
  // a poll, at the next change
  std::erase_if(watches_, [this](const std::unique_ptr<Watch> &watch) {
    if (!watch->removed || (state_ == State::kRunning && !watch->done))
      return false;
    if (watch->thread.joinable()) watch->thread.join();
    return true;
  });

  for (const auto &node : nodes) {
    const bool watched = std::any_of(
        watches_.begin(), watches_.end(), [&node](const auto &watch) {
          return !watch->removed && watch->node == node;
        });
    if (watched) continue;
    auto &watch = watches_.emplace_back(std::make_unique<Watch>(node));
    watch->probe = probe_factory_(node);
    if (state_ == State::kRunning)
      watch->thread = std::thread{&GaleraMonitor::run, this, watch.get()};
  }
}

void GaleraMonitor::start() {
  std::lock_guard lock{mutex_};
  if (state_ != State::kIdle) return;
  state_ = State::kRunning;
  for (auto &watch : watches_) {
    watch->done = false;
    watch->thread = std::thread{&GaleraMonitor::run, this, watch.get()};
  }
}

void GaleraMonitor::stop() {
  std::vector<std::thread> threads;
  {
    std::lock_guard lock{mutex_};
    state_ = State::kStopped;
    for (auto &watch : watches_) threads.push_back(std::move(watch->thread));
  }
  wake_.notify_all();
  changed_.notify_all();
  for (auto &thread : threads)
    if (thread.joinable()) thread.join();
}

void GaleraMonitor::reset() {
  std::lock_guard lock{mutex_};
  if (state_ == State::kRunning) return;
  state_ = State::kIdle;
  // the watches of nodes that left meanwhile; their threads were joined
  sync_watches();
}

void GaleraMonitor::run(Watch *watch) {
  my_thread_self_setname("Failover check");
  std::unique_lock lock{mutex_};
  while (state_ != State::kStopped && !watch->removed) {
    watch->check_requested = false;
    lock.unlock();
    const auto status = watch->probe->check();  // up to the check timeout
    lock.lock();
    if (state_ == State::kStopped || watch->removed) break;

    const int intervals =
        selector_.update(watch->node, status, GaleraSelector::Clock::now());
    if (options_.discover_nodes) sync_watches();
    // members whose status is too old to be used: polled now
    bool recheck = false;
    for (const auto &node : selector_.take_rechecks()) {
      for (auto &other : watches_) {
        if (other->node == node) other->check_requested = recheck = true;
      }
    }
    if (recheck) wake_.notify_all();
    changed_.notify_all();

    wake_.wait_for(lock, options_.check_interval * intervals, [this, watch] {
      return state_ == State::kStopped || watch->removed ||
             watch->check_requested;
    });
  }
  watch->done = true;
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
    // not running: no poll will change the snapshot
    return state_ != State::kRunning || wanted(*selector_.snapshot());
  });
  return selector_.snapshot();
}

void GaleraMonitor::check_now(const Node &node) {
  {
    std::lock_guard lock{mutex_};
    for (auto &watch : watches_)
      if (watch->node == node) watch->check_requested = true;
  }
  wake_.notify_all();
}

}  // namespace collector
