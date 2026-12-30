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

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <chrono>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "collector/destination_galera.h"
#include "collector/galera_monitor.h"
#include "collector/galera_selector.h"
#include "collector/mysql_cache_manager.h"
#include "mock/mock_session.h"
#include "mrsd/compat_client.h"

using namespace testing;
using namespace std::chrono_literals;
using collector::DestinationGalera;
using collector::DestinationProvider;
using collector::GaleraMonitor;
using collector::GaleraNodeProbe;
using collector::GaleraNodeStatus;
using collector::GaleraSelector;
using Node = GaleraSelector::Node;

namespace {

const Node kNode1{mysql_harness::TcpDestination{"node1", 3306}};
const Node kNode2{mysql_harness::TcpDestination{"node2", 3306}};
const Node kNode3{mysql_harness::TcpDestination{"node3", 3306}};

GaleraNodeStatus synced(const std::string &cluster_uuid = "cluster-a") {
  GaleraNodeStatus status;
  status.reachable = true;
  status.is_galera = true;
  status.cluster_status = "Primary";
  status.local_state = GaleraNodeStatus::kStateSynced;
  status.ready = true;
  status.reject_queries = "NONE";
  status.cluster_uuid = cluster_uuid;
  return status;
}

GaleraNodeStatus down() {
  GaleraNodeStatus status;
  status.error = "Can't connect";
  return status;
}

GaleraNodeStatus donor() {
  auto status = synced();
  status.local_state = GaleraNodeStatus::kStateDonor;
  return status;
}

GaleraNodeStatus read_only() {
  auto status = synced();
  status.read_only = true;
  return status;
}

}  // namespace

class GaleraSelectorTest : public Test {
 public:
  void poll(size_t index, const GaleraNodeStatus &status) {
    sut_.update(index, status, now_);
  }
  std::optional<Node> writer() const { return sut_.snapshot()->writer; }
  std::vector<Node> readers() const { return sut_.snapshot()->readers; }

  GaleraSelector::Clock::time_point now_{};
  // three nodes, all of them for writes and for reads
  GaleraSelector sut_{{kNode1, kNode2, kNode3}, {kNode1, kNode2, kNode3}, 30s};
};

TEST_F(GaleraSelectorTest, nothing_is_chosen_before_a_poll) {
  EXPECT_FALSE(writer());
  EXPECT_THAT(readers(), IsEmpty());
  EXPECT_FALSE(sut_.snapshot()->complete);
}

// every daemon with this list chooses the same node: the first usable one
TEST_F(GaleraSelectorTest, writer_is_the_first_usable_node) {
  poll(0, synced());
  poll(1, synced());
  poll(2, synced());
  EXPECT_EQ(kNode1, writer());
  EXPECT_THAT(readers(), ElementsAre(kNode1, kNode2, kNode3));
  EXPECT_TRUE(sut_.snapshot()->complete);
}

// at startup the polls answer in any order: a later node isn't chosen while
// an earlier one hasn't answered, or the writes would start on it and stay
// there for the failback delay
TEST_F(GaleraSelectorTest, no_writer_behind_a_node_not_polled_yet) {
  poll(1, synced());
  EXPECT_FALSE(writer());
  poll(0, synced());
  EXPECT_EQ(kNode1, writer());
}

TEST_F(GaleraSelectorTest, an_unusable_first_node_is_skipped_once_polled) {
  poll(1, synced());
  poll(0, down());
  EXPECT_EQ(kNode2, writer());
}

TEST_F(GaleraSelectorTest, writer_moves_when_its_node_fails) {
  poll(0, synced());
  poll(1, synced());
  poll(2, synced());

  poll(0, down());
  EXPECT_EQ(kNode2, writer());
  EXPECT_THAT(readers(), ElementsAre(kNode2, kNode3));
}

// a node that comes back takes the writes only after the failback delay,
// counted from when it became usable again
TEST_F(GaleraSelectorTest, failback_waits_for_the_delay) {
  poll(0, synced());
  poll(1, synced());
  poll(0, down());
  ASSERT_EQ(kNode2, writer());

  now_ += 5s;
  poll(0, synced());
  EXPECT_EQ(kNode2, writer());

  now_ += 29s;
  poll(0, synced());
  EXPECT_EQ(kNode2, writer());

  now_ += 1s;
  poll(0, synced());
  EXPECT_EQ(kNode1, writer());
}

TEST_F(GaleraSelectorTest, a_flapping_node_starts_its_delay_again) {
  poll(0, synced());
  poll(1, synced());
  poll(0, down());

  poll(0, synced());
  now_ += 20s;
  poll(0, down());
  now_ += 1s;
  poll(0, synced());
  now_ += 20s;
  poll(0, synced());
  EXPECT_EQ(kNode2, writer());
}

// the delay is for taking the writes back, not for taking them over
TEST_F(GaleraSelectorTest, a_node_just_back_is_chosen_when_the_writer_fails) {
  poll(0, synced());
  poll(1, synced());
  poll(2, down());
  poll(0, down());
  ASSERT_EQ(kNode2, writer());

  poll(0, synced());
  poll(1, down());
  EXPECT_EQ(kNode1, writer());
}

TEST_F(GaleraSelectorTest, no_writer_when_no_node_is_usable) {
  poll(0, synced());
  poll(1, down());
  poll(2, down());
  poll(0, down());
  EXPECT_FALSE(writer());
  EXPECT_THAT(readers(), IsEmpty());
}

TEST_F(GaleraSelectorTest, states_that_make_a_node_unusable) {
  auto non_primary = synced();
  non_primary.cluster_status = "non-Primary";
  auto not_ready = synced();
  not_ready.ready = false;
  auto joining = synced();
  joining.local_state = 1;
  auto rejecting = synced();
  rejecting.reject_queries = "ALL";
  GaleraNodeStatus not_galera;
  not_galera.reachable = true;

  for (const auto &status :
       {non_primary, not_ready, joining, rejecting, not_galera, down()}) {
    EXPECT_NE("", status.unusable_reason());
  }
  EXPECT_EQ("", synced().unusable_reason());
  EXPECT_EQ("", donor().unusable_reason());
}

// a healthy node is a donor for a moment each time another one rejoins:
// the writes stay where they are
TEST_F(GaleraSelectorTest, a_donor_keeps_the_writes) {
  poll(0, synced());
  poll(1, synced());
  poll(2, synced());

  poll(0, donor());
  EXPECT_EQ(kNode1, writer());
}

// a desynced node can be far behind: reads use it only as a last resort
TEST_F(GaleraSelectorTest, reads_prefer_synced_nodes) {
  poll(0, donor());
  poll(1, synced());
  poll(2, synced());
  EXPECT_THAT(readers(), ElementsAre(kNode2, kNode3));

  poll(1, down());
  poll(2, down());
  EXPECT_THAT(readers(), ElementsAre(kNode1));
}

// with no Synced reader left the reads go to a Synced writer (no readers:
// the provider gives out the writer), not to a desynced node
TEST(GaleraSelectorLists, reads_prefer_a_synced_writer_to_a_desynced_node) {
  GaleraSelector sut{{kNode1}, {kNode2}, 30s};
  sut.update(0, synced(), {});
  sut.update(1, donor(), {});
  EXPECT_EQ(kNode1, sut.snapshot()->writer);
  EXPECT_THAT(sut.snapshot()->readers, IsEmpty());

  // the writer is desynced as well: the node that is for reads
  sut.update(0, donor(), {});
  EXPECT_THAT(sut.snapshot()->readers, ElementsAre(kNode2));
}

TEST_F(GaleraSelectorTest, a_read_only_node_takes_reads_but_no_writes) {
  poll(0, read_only());
  poll(1, synced());
  poll(2, synced());
  EXPECT_EQ(kNode2, writer());
  EXPECT_THAT(readers(), ElementsAre(kNode1, kNode2, kNode3));
}

// a node of another cluster (a wrong address, a restored copy) is refused
TEST_F(GaleraSelectorTest, the_node_of_another_cluster_is_refused) {
  poll(0, synced("cluster-b"));
  poll(1, synced("cluster-a"));
  poll(2, synced("cluster-a"));
  EXPECT_EQ(kNode2, writer());
  EXPECT_THAT(readers(), ElementsAre(kNode2, kNode3));
}

// one node each: the first configured node's cluster, on every daemon
TEST_F(GaleraSelectorTest, two_clusters_of_the_same_size) {
  poll(0, synced("cluster-b"));
  poll(1, synced("cluster-a"));
  poll(2, down());
  EXPECT_EQ(kNode1, writer());
  EXPECT_THAT(readers(), ElementsAre(kNode1));
}

TEST(GaleraSelectorLists, nodes_are_polled_once) {
  GaleraSelector sut{{kNode1, kNode2}, {kNode2, kNode3}, 30s};
  EXPECT_THAT(sut.nodes(), ElementsAre(kNode1, kNode2, kNode3));

  // node3 is for reads only, node1 for writes only
  sut.update(0, down(), {});
  sut.update(1, down(), {});
  sut.update(2, synced(), {});
  EXPECT_FALSE(sut.snapshot()->writer);
  EXPECT_THAT(sut.snapshot()->readers, ElementsAre(kNode3));

  sut.update(0, synced(), {});
  EXPECT_EQ(kNode1, sut.snapshot()->writer);
  EXPECT_THAT(sut.snapshot()->readers, ElementsAre(kNode3));
}

namespace {

// What the nodes answer, set by the test and read by the monitor's threads.
class FakeCluster {
 public:
  void set(const Node &node, const GaleraNodeStatus &status) {
    std::lock_guard lock{mutex_};
    status_[node.str()] = status;
  }

  GaleraNodeStatus get(const Node &node) {
    std::lock_guard lock{mutex_};
    ++polls_[node.str()];
    return status_[node.str()];
  }

  int polls(const Node &node) {
    std::lock_guard lock{mutex_};
    return polls_[node.str()];
  }

  GaleraMonitor::ProbeFactory probes() {
    return [this](const Node &node) {
      class Probe : public GaleraNodeProbe {
       public:
        Probe(FakeCluster *cluster, const Node &node)
            : cluster_{cluster}, node_{node} {}
        GaleraNodeStatus check() override { return cluster_->get(node_); }

       private:
        FakeCluster *cluster_;
        Node node_;
      };
      return std::make_unique<Probe>(this, node);
    };
  }

 private:
  std::mutex mutex_;
  std::map<std::string, GaleraNodeStatus> status_;
  std::map<std::string, int> polls_;
};

GaleraMonitor::Options options(std::chrono::milliseconds interval) {
  GaleraMonitor::Options result;
  result.check_interval = interval;
  result.check_timeout = 1s;
  result.failback_delay = 30s;
  return result;
}

}  // namespace

class GaleraMonitorTest : public Test {
 public:
  void SetUp() override {
    for (const auto &node : {kNode1, kNode2, kNode3})
      cluster_.set(node, synced());
  }

  void make(std::chrono::milliseconds interval = 10ms) {
    sut_ = std::make_shared<GaleraMonitor>(
        std::vector<Node>{kNode1, kNode2, kNode3},
        std::vector<Node>{kNode2, kNode3}, options(interval),
        cluster_.probes());
    rw_ = std::make_unique<DestinationGalera>(
        sut_, DestinationGalera::Role::kReadWrite, mrs::SslConfiguration{});
    ro_ = std::make_unique<DestinationGalera>(
        sut_, DestinationGalera::Role::kReadOnly, mrs::SslConfiguration{});
  }

  // starts the monitor and waits until every node was polled once
  void start() {
    sut_->start();
    ASSERT_TRUE(
        sut_->wait_for([](const auto &s) { return s.complete; })->complete);
  }

  FakeCluster cluster_;
  std::shared_ptr<GaleraMonitor> sut_;
  std::unique_ptr<DestinationGalera> rw_;
  std::unique_ptr<DestinationGalera> ro_;
};

TEST_F(GaleraMonitorTest, writes_go_to_the_writer) {
  make();
  start();
  EXPECT_EQ(kNode1, rw_->get_node(DestinationProvider::kNoWait));
  EXPECT_TRUE(rw_->is_dynamic());
}

// before the first polls have answered there is no node, and no waiting for
// one unless asked for
TEST_F(GaleraMonitorTest, no_node_before_the_monitor_runs) {
  make();
  EXPECT_FALSE(rw_->get_node(DestinationProvider::kNoWait));
  sut_->start();
  EXPECT_EQ(kNode1, rw_->get_node(DestinationProvider::kWaitUntilAvaiable));
}

// the debug control of the daemon stops and starts the service again
TEST_F(GaleraMonitorTest, starts_again_after_a_reset) {
  make();
  start();
  sut_->stop();
  sut_->start();  // stopped: stays so
  cluster_.set(kNode1, down());
  EXPECT_EQ(kNode1, rw_->get_node(DestinationProvider::kWaitUntilAvaiable));

  sut_->reset();
  sut_->start();
  EXPECT_EQ(kNode2,
            sut_->wait_for([](const auto &s) { return s.writer == kNode2; })
                ->writer);
}

TEST_F(GaleraMonitorTest, reads_take_the_readers_in_turn) {
  make();
  start();
  const auto first = ro_->get_node(DestinationProvider::kNoWait);
  const auto second = ro_->get_node(DestinationProvider::kNoWait);
  const auto third = ro_->get_node(DestinationProvider::kNoWait);
  EXPECT_THAT((std::vector{first, second}),
              UnorderedElementsAre(kNode2, kNode3));
  EXPECT_EQ(first, third);
}

TEST_F(GaleraMonitorTest, reads_go_to_the_writer_without_a_reader) {
  cluster_.set(kNode2, down());
  cluster_.set(kNode3, down());
  make();
  start();
  EXPECT_EQ(kNode1, ro_->get_node(DestinationProvider::kNoWait));
  EXPECT_TRUE(ro_->is_node_supported(kNode1));
  EXPECT_FALSE(ro_->is_node_supported(kNode2));
}

// a pooled connection is kept only while its node is still the one to use
TEST_F(GaleraMonitorTest, connections_to_the_old_writer_are_not_kept) {
  make();
  start();
  ASSERT_EQ(kNode1, rw_->get_node(DestinationProvider::kNoWait));
  EXPECT_TRUE(rw_->is_node_supported(kNode1));
  EXPECT_FALSE(rw_->is_node_supported(kNode2));
  EXPECT_TRUE(ro_->is_node_supported(kNode2));
  EXPECT_FALSE(ro_->is_node_supported(kNode1));

  cluster_.set(kNode1, down());
  const auto snapshot =
      sut_->wait_for([](const auto &s) { return s.writer == kNode2; });
  ASSERT_EQ(kNode2, snapshot->writer);
  EXPECT_FALSE(rw_->is_node_supported(kNode1));
  EXPECT_TRUE(rw_->is_node_supported(kNode2));
}

TEST_F(GaleraMonitorTest, no_node_is_reported_without_waiting) {
  for (const auto &node : {kNode1, kNode2, kNode3}) cluster_.set(node, down());
  make();
  start();

  const auto before = std::chrono::steady_clock::now();
  EXPECT_FALSE(rw_->get_node(DestinationProvider::kNoWait));
  EXPECT_FALSE(ro_->get_node(DestinationProvider::kNoWait));
  EXPECT_LT(std::chrono::steady_clock::now() - before, sut_->max_wait());
}

// the metadata monitor asks with a wait: it gets the node as soon as one is
// usable again
TEST_F(GaleraMonitorTest, a_waiting_request_gets_the_node_that_comes_back) {
  for (const auto &node : {kNode1, kNode2, kNode3}) cluster_.set(node, down());
  make();
  start();

  cluster_.set(kNode3, synced());
  EXPECT_EQ(kNode3, rw_->get_node(DestinationProvider::kWaitUntilAvaiable));
}

// a request that failed on a node has it polled at once, not at its turn
TEST_F(GaleraMonitorTest, check_now_polls_at_once) {
  make(1h);
  start();
  ASSERT_EQ(kNode1, rw_->get_node(DestinationProvider::kNoWait));
  ASSERT_EQ(1, cluster_.polls(kNode1));

  cluster_.set(kNode1, down());
  sut_->check_now(kNode1);
  EXPECT_EQ(kNode2,
            sut_->wait_for([](const auto &s) { return s.writer == kNode2; })
                ->writer);
  EXPECT_EQ(2, cluster_.polls(kNode1));
  EXPECT_EQ(1, cluster_.polls(kNode2));
}

// what the pools and connections report: a failed node is polled at once
TEST_F(GaleraMonitorTest, a_reported_failure_polls_the_node_at_once) {
  make(1h);
  start();

  cluster_.set(kNode1, down());
  rw_->report_failure(kNode1);
  EXPECT_EQ(
      kNode2,
      sut_->wait_for([](const auto &s) { return s.writer == kNode2; })->writer);
  EXPECT_EQ(2, cluster_.polls(kNode1));
}

// the daemon stops while something waits for a node
TEST_F(GaleraMonitorTest, stop_ends_the_waits) {
  for (const auto &node : {kNode1, kNode2, kNode3}) cluster_.set(node, down());
  make(1h);
  start();

  std::thread stopper{[this] {
    std::this_thread::sleep_for(50ms);
    sut_->stop();
  }};
  const auto before = std::chrono::steady_clock::now();
  EXPECT_FALSE(rw_->get_node(DestinationProvider::kWaitUntilAvaiable));
  EXPECT_LT(std::chrono::steady_clock::now() - before, sut_->max_wait());
  stopper.join();
}

// --- connections and pools (M6.2)

TEST(GaleraFailoverErrors, the_errors_that_put_the_node_in_doubt) {
  for (unsigned code : {2002u, 2003u, 2005u, 2006u, 2013u, 2026u, 1047u, 1180u})
    EXPECT_TRUE(collector::is_node_failure(code)) << code;
  // a certification conflict or deadlock, a wrong statement, a duplicate key
  for (unsigned code : {1213u, 1064u, 1062u, 2014u, 0u})
    EXPECT_FALSE(collector::is_node_failure(code)) << code;
}

namespace {

class SessionOnNode : public NiceMock<MockMySQLSession> {
 public:
  explicit SessionOnNode(const Node &node) {
    ConnectionParameters params;
    params.conn_opts.destination = node;
    ON_CALL(*this, get_connection_parameters()).WillByDefault(Return(params));
  }
  bool has_data_on_socket() override { return false; }
};

}  // namespace

class GaleraFailoverPoolTest : public GaleraMonitorTest {
 public:
  void SetUp() override {
    GaleraMonitorTest::SetUp();
    make(1h);
    start();
    collector::ConnectionConfiguration configuration;
    configuration.type_ = collector::kMySQLConnectionUserdataRW;
    configuration.provider_ = rw_.get();
    callbacks_ = std::make_unique<Callbacks>(configuration);
  }

  void move_writes_to_node2() {
    cluster_.set(kNode1, down());
    sut_->check_now(kNode1);
    ASSERT_EQ(kNode2,
              sut_->wait_for([](const auto &s) { return s.writer == kNode2; })
                  ->writer);
  }

  using Callbacks = collector::MysqlCacheManager::MysqlCacheCallbacks;
  std::unique_ptr<Callbacks> callbacks_;
};

TEST_F(GaleraFailoverPoolTest, an_idle_connection_to_the_writer_is_reused) {
  SessionOnNode session{kNode1};
  EXPECT_TRUE(callbacks_->object_retrived_from_cache(&session));
}

// the pool is not emptied when the writer changes: each connection is
// checked when it is taken out
TEST_F(GaleraFailoverPoolTest, an_idle_connection_to_a_left_node_is_dropped) {
  SessionOnNode session{kNode1};
  move_writes_to_node2();
  EXPECT_FALSE(callbacks_->object_retrived_from_cache(&session));
}

TEST_F(GaleraFailoverPoolTest, a_connection_to_a_left_node_is_not_kept) {
  SessionOnNode session{kNode1};
  ON_CALL(session, is_connected()).WillByDefault(Return(true));
  ON_CALL(session, last_errno()).WillByDefault(Return(0));
  move_writes_to_node2();
  EXPECT_FALSE(callbacks_->object_before_cache(&session, false));
}

TEST_F(GaleraFailoverPoolTest, a_reconnect_goes_to_the_writer_of_the_moment) {
  SessionOnNode session{kNode1};
  session.set_destination_provider(rw_.get());
  session.set_initial_sqls({"SET ROLE r"});
  move_writes_to_node2();

  InSequence seq;
  EXPECT_CALL(session, disconnect());
  EXPECT_CALL(session,
              connect_and_set_opts(
                  Field(&MockMySQLSession::ConnectionParameters::conn_opts,
                        Field(&MockMySQLSession::ConnectionParameters::
                                  ConnOptions::destination,
                              kNode2)),
                  ElementsAre("SET ROLE r")));
  session.reconnect();
}

TEST_F(GaleraFailoverPoolTest, no_reconnect_without_a_usable_node) {
  SessionOnNode session{kNode1};
  session.set_destination_provider(rw_.get());
  for (const auto &node : {kNode1, kNode2, kNode3}) {
    cluster_.set(node, down());
    sut_->check_now(node);
  }
  ASSERT_FALSE(sut_->wait_for([](const auto &s) { return !s.writer; })->writer);

  EXPECT_CALL(session, connect_and_set_opts(_, _)).Times(0);
  EXPECT_THROW(session.reconnect(), collector::NoDestinationError);
}

// --- reads after writes (M6.3)

TEST(GaleraFailoverSyncReads, the_connections_of_a_cluster_wait) {
  using collector::ConnectionConfiguration;
  mrs::Configuration configuration;
  configuration.failover_mode_ = mrs::Configuration::FailoverMode::kGalera;

  // the write connections too: they run reads, and a node may become the
  // writer before it has applied the last writes of the one before
  for (auto type : {collector::kMySQLConnectionMetadataRO,
                    collector::kMySQLConnectionUserdataRO,
                    collector::kMySQLConnectionMetadataRW,
                    collector::kMySQLConnectionUserdataRW})
    EXPECT_TRUE(ConnectionConfiguration(type, configuration).sync_reads_);

  configuration.failover_sync_reads_ = false;
  EXPECT_FALSE(ConnectionConfiguration(collector::kMySQLConnectionUserdataRO,
                                       configuration)
                   .sync_reads_);

  configuration.failover_sync_reads_ = true;
  configuration.failover_mode_ = mrs::Configuration::FailoverMode::kNone;
  EXPECT_FALSE(ConnectionConfiguration(collector::kMySQLConnectionUserdataRO,
                                       configuration)
                   .sync_reads_);
}

// --- the status endpoint (M6.4)

TEST(GaleraFailoverStatus, the_state_of_every_node) {
  GaleraSelector sut{{kNode1, kNode2}, {kNode2, kNode3}, 30s};
  EXPECT_EQ(R"({"mode":"galera","writer":null,"nodes":[]})",
            sut.snapshot()->to_json());

  sut.update(0, synced(), {});
  sut.update(1, down(), {});
  EXPECT_EQ(
      R"({"mode":"galera","writer":"node1:3306","nodes":[)"
      R"({"address":"node1:3306","readWrite":true,"readOnly":false,)"
      R"("state":"synced","serverReadOnly":false,"writes":true,"reads":true},)"
      R"({"address":"node2:3306","readWrite":true,"readOnly":true,)"
      R"("state":"unusable","reason":"Can't connect",)"
      R"("writes":false,"reads":false},)"
      R"({"address":"node3:3306","readWrite":false,"readOnly":true,)"
      R"("state":"unknown","writes":false,"reads":false}]})",
      sut.snapshot()->to_json());

  sut.update(2, donor(), {});
  const auto json = sut.snapshot()->to_json();
  EXPECT_THAT(json, HasSubstr(R"("address":"node3:3306","readWrite":false,)"
                              R"("readOnly":true,"state":"desynced")"));
  // the writer is Synced: it keeps the reads
  EXPECT_THAT(json, HasSubstr(R"("serverReadOnly":false,"writes":false,)"
                              R"("reads":false}]})"));
}
