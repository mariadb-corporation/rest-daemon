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

#include "collector/destination_failover.h"
#include "collector/failover_monitor.h"
#include "collector/galera_selector.h"
#include "collector/mysql_cache_manager.h"
#include "mock/mock_session.h"
#include "mrsd/compat_client.h"

using namespace testing;
using namespace std::chrono_literals;
using collector::DestinationFailover;
using collector::DestinationProvider;
using collector::FailoverMonitor;
using collector::FailoverNodeProbe;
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
    sut_.update(sut_.nodes().at(index), status, now_);
  }
  std::optional<Node> writer() const { return sut_.snapshot()->writer; }
  std::vector<Node> readers() const { return sut_.snapshot()->readers; }

  GaleraSelector::Clock::time_point now_{};
  // three nodes, all of them for writes and for reads
  GaleraSelector sut_{{kNode1, kNode2, kNode3}, {kNode1, kNode2, kNode3}, 30s};
};

// the same node configured by its name and by its IP: used once
TEST(GaleraSelectorLists, a_node_configured_twice_is_used_once) {
  GaleraSelector sut{{kNode1, kNode2, kNode3}, {kNode1, kNode2, kNode3}, 30s};
  auto first = synced();
  first.node_uuid = "a";
  auto other = synced();
  other.node_uuid = "b";
  sut.update(kNode1, first, {});
  sut.update(kNode2, first, {});
  sut.update(kNode3, other, {});

  EXPECT_EQ(kNode1, sut.snapshot()->writer);
  EXPECT_THAT(sut.snapshot()->readers, ElementsAre(kNode1, kNode3));
  EXPECT_THAT(sut.snapshot()->nodes[1].reason,
              HasSubstr("configured under a second address"));

  // its first address fails: the second one is the node
  sut.update(kNode1, down(), {});
  EXPECT_EQ(kNode2, sut.snapshot()->writer);
  EXPECT_THAT(sut.snapshot()->readers, ElementsAre(kNode2, kNode3));
}

// the name in the read-write list, the IP in the read-only one: the node
// still takes the reads
TEST(GaleraSelectorLists, a_second_address_for_another_role_is_used) {
  GaleraSelector sut{{kNode1}, {kNode2, kNode3}, 30s};
  auto first = synced();
  first.node_uuid = "a";
  auto other = synced();
  other.node_uuid = "b";
  sut.update(kNode1, first, {});
  sut.update(kNode2, first, {});
  sut.update(kNode3, other, {});

  EXPECT_EQ(kNode1, sut.snapshot()->writer);
  EXPECT_THAT(sut.snapshot()->readers, ElementsAre(kNode2, kNode3));
  EXPECT_THAT(sut.snapshot()->nodes[1].reason, IsEmpty());
}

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
  sut.update(sut.nodes().at(0), synced(), {});
  sut.update(sut.nodes().at(1), donor(), {});
  EXPECT_EQ(kNode1, sut.snapshot()->writer);
  EXPECT_THAT(sut.snapshot()->readers, IsEmpty());

  // the writer is desynced as well: the node that is for reads
  sut.update(sut.nodes().at(0), donor(), {});
  EXPECT_THAT(sut.snapshot()->readers, ElementsAre(kNode2));
}

TEST_F(GaleraSelectorTest, a_read_only_node_takes_reads_but_no_writes) {
  poll(0, read_only());
  poll(1, synced());
  poll(2, synced());
  EXPECT_EQ(kNode2, writer());
  EXPECT_THAT(readers(), ElementsAre(kNode1, kNode2, kNode3));
}

// A cluster that is run with one writable node: the others are read-only,
// and who moves the writes makes the old writer read-only first.
class GaleraWriterSwitchTest : public Test {
 public:
  void SetUp() override {
    sut_.update(kNode1, synced(), start_);
    sut_.update(kNode2, read_only(), start_);
    sut_.update(kNode3, read_only(), start_);
  }

  const GaleraSelector::Clock::time_point start_{};
  // a new writer is waited for for 5 s
  GaleraSelector sut_{
      {kNode1, kNode2, kNode3}, {kNode1, kNode2, kNode3}, 30s, false, 5s};
};

TEST_F(GaleraWriterSwitchTest, a_new_writer_is_waited_for) {
  EXPECT_EQ(kNode1, sut_.snapshot()->writer);
  EXPECT_FALSE(sut_.snapshot()->awaiting_writer);

  sut_.update(kNode1, read_only(), start_ + 1s);
  EXPECT_FALSE(sut_.snapshot()->writer);
  EXPECT_TRUE(sut_.snapshot()->awaiting_writer);
  // the old writer still takes reads
  EXPECT_THAT(sut_.snapshot()->readers, ElementsAre(kNode1, kNode2, kNode3));

  sut_.update(kNode3, synced(), start_ + 2s);
  EXPECT_EQ(kNode3, sut_.snapshot()->writer);
  EXPECT_FALSE(sut_.snapshot()->awaiting_writer);
}

TEST_F(GaleraWriterSwitchTest, a_writer_that_does_not_come_is_given_up) {
  sut_.update(kNode1, read_only(), start_ + 1s);
  sut_.update(kNode1, read_only(), start_ + 5s);
  EXPECT_TRUE(sut_.snapshot()->awaiting_writer);
  sut_.update(kNode1, read_only(), start_ + 6s);
  EXPECT_FALSE(sut_.snapshot()->awaiting_writer);
}

// nobody makes another node writable the moment the writer dies
TEST_F(GaleraWriterSwitchTest, a_writer_that_died_is_not_waited_for) {
  sut_.update(kNode1, down(), start_ + 1s);
  EXPECT_FALSE(sut_.snapshot()->writer);
  EXPECT_FALSE(sut_.snapshot()->awaiting_writer);
}

// the cluster lost its quorum while the writes were moved: no writer comes
TEST_F(GaleraWriterSwitchTest, a_wait_ends_when_no_node_is_usable) {
  sut_.update(kNode1, read_only(), start_ + 1s);
  ASSERT_TRUE(sut_.snapshot()->awaiting_writer);
  sut_.update(kNode1, down(), start_ + 2s);
  EXPECT_TRUE(sut_.snapshot()->awaiting_writer);
  sut_.update(kNode2, down(), start_ + 2s);
  sut_.update(kNode3, down(), start_ + 2s);
  EXPECT_FALSE(sut_.snapshot()->awaiting_writer);
}

// the only node that is configured for writes: no other one can take them
TEST(GaleraWriterSwitch, the_only_node_for_writes_is_not_waited_for) {
  const GaleraSelector::Clock::time_point start{};
  GaleraSelector sut{{kNode1}, {kNode1, kNode2, kNode3}, 30s, false, 5s};
  sut.update(kNode1, synced(), start);
  sut.update(kNode2, synced(), start);
  sut.update(kNode3, synced(), start);
  ASSERT_EQ(kNode1, sut.snapshot()->writer);

  sut.update(kNode1, read_only(), start + 1s);
  EXPECT_FALSE(sut.snapshot()->writer);
  EXPECT_FALSE(sut.snapshot()->awaiting_writer);
}

TEST_F(GaleraSelectorTest, a_writer_made_read_only_gives_way_at_once) {
  poll(0, synced());
  poll(1, synced());
  poll(2, synced());
  poll(0, read_only());
  EXPECT_EQ(kNode2, writer());
  EXPECT_FALSE(sut_.snapshot()->awaiting_writer);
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
  sut.update(sut.nodes().at(0), down(), {});
  sut.update(sut.nodes().at(1), down(), {});
  sut.update(sut.nodes().at(2), synced(), {});
  EXPECT_FALSE(sut.snapshot()->writer);
  EXPECT_THAT(sut.snapshot()->readers, ElementsAre(kNode3));

  sut.update(sut.nodes().at(0), synced(), {});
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

  FailoverMonitor::ProbeFactory probes() {
    return [this](const Node &node) {
      class Probe : public FailoverNodeProbe {
       public:
        Probe(FakeCluster *cluster, const Node &node)
            : cluster_{cluster}, node_{node} {}
        collector::FailoverNodeStatus check() override {
          return cluster_->get(node_);
        }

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

FailoverMonitor::Options options(std::chrono::milliseconds interval) {
  FailoverMonitor::Options result;
  result.check_interval = interval;
  result.check_timeout = 1s;
  result.failback_delay = 30s;
  return result;
}

}  // namespace

class FailoverMonitorTest : public Test {
 public:
  void SetUp() override {
    for (const auto &node : {kNode1, kNode2, kNode3})
      cluster_.set(node, synced());
  }

  void make(std::chrono::milliseconds interval = 10ms) {
    sut_ = std::make_shared<FailoverMonitor>(
        std::vector<Node>{kNode1, kNode2, kNode3},
        std::vector<Node>{kNode2, kNode3}, options(interval),
        cluster_.probes());
    rw_ = std::make_unique<DestinationFailover>(
        sut_, DestinationFailover::Role::kReadWrite, mrs::SslConfiguration{});
    ro_ = std::make_unique<DestinationFailover>(
        sut_, DestinationFailover::Role::kReadOnly, mrs::SslConfiguration{});
  }

  // starts the monitor and waits until every node was polled once
  void start() {
    sut_->start();
    ASSERT_TRUE(
        sut_->wait_for([](const auto &s) { return s.complete; })->complete);
  }

  FakeCluster cluster_;
  std::shared_ptr<FailoverMonitor> sut_;
  std::unique_ptr<DestinationFailover> rw_;
  std::unique_ptr<DestinationFailover> ro_;
};

TEST_F(FailoverMonitorTest, writes_go_to_the_writer) {
  make();
  start();
  EXPECT_EQ(kNode1, rw_->get_node(DestinationProvider::kNoWait));
  EXPECT_TRUE(rw_->is_dynamic());
}

// a request that doesn't wait for a usable node still waits for the first
// answer of a node that wasn't polled yet
TEST_F(FailoverMonitorTest, a_request_waits_for_the_first_polls) {
  make();
  sut_->start();
  EXPECT_EQ(kNode1, rw_->get_node(DestinationProvider::kNoWait));
}

// but not once every node has answered and none can be used
TEST_F(FailoverMonitorTest, no_wait_when_no_node_can_be_used) {
  for (const auto &node : {kNode1, kNode2, kNode3}) cluster_.set(node, down());
  make(1s);
  start();
  const auto before = std::chrono::steady_clock::now();
  EXPECT_FALSE(rw_->get_node(DestinationProvider::kNoWait));
  EXPECT_LT(std::chrono::steady_clock::now() - before, 500ms);
}

// before the monitor runs there is no node, and nothing to wait for
TEST_F(FailoverMonitorTest, no_node_before_the_monitor_runs) {
  make();
  EXPECT_FALSE(rw_->get_node(DestinationProvider::kNoWait));
  sut_->start();
  EXPECT_EQ(kNode1, rw_->get_node(DestinationProvider::kWaitUntilAvaiable));
}

// the debug control of the daemon stops and starts the service again
TEST_F(FailoverMonitorTest, starts_again_after_a_reset) {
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

TEST_F(FailoverMonitorTest, reads_take_the_readers_in_turn) {
  make();
  start();
  const auto first = ro_->get_node(DestinationProvider::kNoWait);
  const auto second = ro_->get_node(DestinationProvider::kNoWait);
  const auto third = ro_->get_node(DestinationProvider::kNoWait);
  EXPECT_THAT((std::vector{first, second}),
              UnorderedElementsAre(kNode2, kNode3));
  EXPECT_EQ(first, third);
}

TEST_F(FailoverMonitorTest, reads_go_to_the_writer_without_a_reader) {
  cluster_.set(kNode2, down());
  cluster_.set(kNode3, down());
  make();
  start();
  EXPECT_EQ(kNode1, ro_->get_node(DestinationProvider::kNoWait));
  EXPECT_TRUE(ro_->is_node_supported(kNode1));
  EXPECT_FALSE(ro_->is_node_supported(kNode2));
}

// a pooled connection is kept only while its node is still the one to use
TEST_F(FailoverMonitorTest, connections_to_the_old_writer_are_not_kept) {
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

TEST_F(FailoverMonitorTest, no_node_is_reported_without_waiting) {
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
TEST_F(FailoverMonitorTest, a_waiting_request_gets_the_node_that_comes_back) {
  for (const auto &node : {kNode1, kNode2, kNode3}) cluster_.set(node, down());
  make();
  start();

  cluster_.set(kNode3, synced());
  EXPECT_EQ(kNode3, rw_->get_node(DestinationProvider::kWaitUntilAvaiable));
}

// a request that failed on a node has it polled at once, not at its turn
TEST_F(FailoverMonitorTest, check_now_polls_at_once) {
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
TEST_F(FailoverMonitorTest, a_reported_failure_polls_the_node_at_once) {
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
TEST_F(FailoverMonitorTest, stop_ends_the_waits) {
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
  bool is_connected() noexcept override { return true; }
};

}  // namespace

class GaleraFailoverPoolTest : public FailoverMonitorTest {
 public:
  void SetUp() override {
    FailoverMonitorTest::SetUp();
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

  sut.update(sut.nodes().at(0), synced(), {});
  sut.update(sut.nodes().at(1), down(), {});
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

  sut.update(sut.nodes().at(2), donor(), {});
  const auto json = sut.snapshot()->to_json();
  EXPECT_THAT(json, HasSubstr(R"("address":"node3:3306","readWrite":false,)"
                              R"("readOnly":true,"state":"desynced")"));
  // the writer is Synced: it keeps the reads
  EXPECT_THAT(json, HasSubstr(R"("serverReadOnly":false,"writes":false,)"
                              R"("reads":false}]})"));
}

// --- finding the cluster's members (M6.5)

namespace {

const Node kNode4{mysql_harness::TcpDestination{"node4", 3306}};
const Node kNode5{mysql_harness::TcpDestination{"node5", 3306}};

GaleraNodeStatus member(const std::string &node_uuid,
                        std::vector<std::string> members,
                        GaleraNodeStatus status = synced()) {
  status.node_uuid = node_uuid;
  status.members = std::move(members);
  return status;
}

const std::vector<std::string> kFiveMembers{
    "node1:3306", "node2:3306", "node5:3306", "node4:3306", "node3:3306"};

}  // namespace

class GaleraDiscoveryTest : public Test {
 public:
  std::optional<Node> writer() { return sut_.snapshot()->writer; }
  std::vector<Node> readers() { return sut_.snapshot()->readers; }

  // node1 and node2 are configured, for writes and reads
  GaleraSelector sut_{{kNode1, kNode2}, {kNode1, kNode2}, 30s, true};
};

TEST_F(GaleraDiscoveryTest, a_member_that_is_not_usable_is_polled_rarely) {
  EXPECT_EQ(1, sut_.update(kNode1, member("n1", kFiveMembers), {}));
  EXPECT_EQ(1, sut_.update(kNode2, down(), {}));
  EXPECT_EQ(1, sut_.update(kNode4, member("n4", kFiveMembers), {}));
  EXPECT_EQ(int{GaleraSelector::kUnusableMemberIntervals},
            sut_.update(kNode5, down(), {}));
  EXPECT_EQ(1, sut_.update(kNode5, member("n5", kFiveMembers), {}));
}

TEST(GaleraDiscoveryOff, the_member_list_is_ignored) {
  GaleraSelector sut{{kNode1}, {kNode1}, 30s};
  sut.update(kNode1, member("n1", kFiveMembers), {});
  EXPECT_THAT(sut.nodes(), ElementsAre(kNode1));
}

// the configured nodes first, in their order; then the others by address, so
// that every daemon has the same order
TEST_F(GaleraDiscoveryTest, members_come_after_the_configured_nodes) {
  sut_.update(kNode2, member("n2", kFiveMembers), {});
  EXPECT_THAT(sut_.nodes(),
              ElementsAre(kNode1, kNode2, kNode3, kNode4, kNode5));
  // not polled yet: not used
  EXPECT_THAT(readers(), ElementsAre(kNode2));
}

TEST_F(GaleraDiscoveryTest, a_member_takes_reads_once_it_was_polled) {
  sut_.update(kNode1, member("n1", kFiveMembers), {});
  sut_.update(kNode2, member("n2", kFiveMembers), {});
  sut_.update(kNode4, member("n4", kFiveMembers), {});
  EXPECT_EQ(kNode1, writer());
  EXPECT_THAT(readers(), ElementsAre(kNode1, kNode2, kNode4));
  EXPECT_TRUE(sut_.snapshot()->nodes[3].discovered);
  EXPECT_FALSE(sut_.snapshot()->nodes[1].discovered);
}

TEST(GaleraDiscoveryRoles, without_nodes_for_reads_a_member_takes_none) {
  GaleraSelector sut{{kNode1}, {}, 30s, true};
  sut.update(kNode1, member("n1", {"node1:3306", "node2:3306"}), {});
  sut.update(kNode2, member("n2", {"node1:3306", "node2:3306"}), {});
  EXPECT_THAT(sut.snapshot()->readers, IsEmpty());
  EXPECT_EQ(kNode1, sut.snapshot()->writer);
}

// writes go to a member only when no configured node can take them, and
// return to a configured one
TEST_F(GaleraDiscoveryTest, a_member_is_the_last_choice_for_writes) {
  GaleraSelector::Clock::time_point now{};
  for (const auto &node : {kNode1, kNode2, kNode3, kNode4, kNode5})
    sut_.update(node, member(node.str(), kFiveMembers), now);
  EXPECT_EQ(kNode1, writer());

  sut_.update(kNode1, down(), now);
  EXPECT_EQ(kNode2, writer());
  sut_.update(kNode2, down(), now);
  EXPECT_EQ(kNode3, writer());

  sut_.update(kNode2, member("n2", kFiveMembers), now += 10s);
  EXPECT_EQ(kNode3, writer());
  sut_.update(kNode2, member("n2", kFiveMembers), now += 30s);
  EXPECT_EQ(kNode2, writer());
}

// the writer's place in the list changes when a node before it comes or goes
TEST_F(GaleraDiscoveryTest, the_writer_stays_when_the_member_list_changes) {
  for (const auto &node : {kNode1, kNode2})
    sut_.update(node, member(node.str(), {"node5:3306"}), {});
  sut_.update(kNode5, member("n5", {"node5:3306"}), {});
  sut_.update(kNode1, down(), {});
  sut_.update(kNode2, down(), {});
  ASSERT_EQ(kNode5, writer());

  sut_.update(kNode5, member("n5", {"node5:3306", "node3:3306"}), {});
  EXPECT_THAT(sut_.nodes(), ElementsAre(kNode1, kNode2, kNode3, kNode5));
  EXPECT_EQ(kNode5, writer());
}

TEST_F(GaleraDiscoveryTest, a_member_that_left_the_list_is_dropped) {
  sut_.update(kNode1, member("n1", kFiveMembers), {});
  sut_.update(kNode3, member("n3", kFiveMembers), {});
  ASSERT_THAT(readers(), ElementsAre(kNode1, kNode3));

  sut_.update(kNode1, member("n1", {"node1:3306", "node2:3306"}), {});
  // node3 still lists itself and the others, but then it left as well
  EXPECT_THAT(sut_.nodes(),
              ElementsAre(kNode1, kNode2, kNode3, kNode4, kNode5));
  sut_.update(kNode3, down(), {});
  EXPECT_THAT(sut_.nodes(), ElementsAre(kNode1, kNode2));
  EXPECT_THAT(readers(), ElementsAre(kNode1));
  // a late answer of its poll is ignored
  sut_.update(kNode3, member("n3", kFiveMembers), {});
  EXPECT_THAT(sut_.nodes(), ElementsAre(kNode1, kNode2));
}

// a configured node is never dropped, and without a usable node there is no
// list: what is known stays
TEST_F(GaleraDiscoveryTest, nothing_is_dropped_without_a_list) {
  sut_.update(kNode1, member("n1", {"node3:3306"}), {});
  EXPECT_THAT(sut_.nodes(), ElementsAre(kNode1, kNode2, kNode3));
  sut_.update(kNode1, down(), {});
  EXPECT_THAT(sut_.nodes(), ElementsAre(kNode1, kNode2, kNode3));
}

// a node that doesn't know its port lists 0: the port of the node that lists
// it (M6.0); a member without a host is skipped
TEST(GaleraDiscoveryAddresses, port_0_is_the_port_of_the_node_that_lists_it) {
  const Node node{mysql_harness::TcpDestination{"db1", 3307}};
  GaleraSelector sut{{node}, {}, 30s, true};
  sut.update(node, member("n1", {"db1:0", "db2:0", "", ":0", "db3:4000"}), {});
  EXPECT_THAT(
      sut.nodes(),
      ElementsAre(node, Node{mysql_harness::TcpDestination{"db2", 3307}},
                  Node{mysql_harness::TcpDestination{"db3", 4000}}));
}

// the configured address and the advertised one differ (a container behind a
// published port, a name and an IP address): the node's id tells
TEST_F(GaleraDiscoveryTest, a_node_found_under_a_second_address_is_not_used) {
  const std::vector<std::string> list{"node3:3306", "node4:3306"};
  sut_.update(kNode1, member("n1", list), {});
  sut_.update(kNode2, member("n2", list), {});
  sut_.update(kNode3, member("n1", list), {});
  sut_.update(kNode4, member("n4", list), {});
  EXPECT_THAT(readers(), ElementsAre(kNode1, kNode2, kNode4));
  EXPECT_THAT(sut_.snapshot()->nodes[2].reason,
              HasSubstr("it is the node node1:3306"));
}

// the second address was polled rarely: what it last said is old when the
// configured address stops answering, and the node may be gone
TEST_F(GaleraDiscoveryTest, a_second_address_is_polled_before_it_is_used) {
  const std::vector<std::string> list{"node1:3306", "node2:3306", "node3:3306"};
  sut_.update(kNode1, member("n1", list), {});
  sut_.update(kNode2, member("n2", list), {});
  sut_.update(kNode3, member("n1", list), {});
  EXPECT_THAT(sut_.take_rechecks(), IsEmpty());

  sut_.update(kNode1, down(), {});
  EXPECT_THAT(readers(), ElementsAre(kNode2));
  EXPECT_THAT(sut_.take_rechecks(), ElementsAre(kNode3));

  sut_.update(kNode3, member("n1", list), {});
  EXPECT_THAT(readers(), ElementsAre(kNode2, kNode3));
  EXPECT_THAT(sut_.take_rechecks(), IsEmpty());
}

// the configured nodes say which cluster it is, whatever was polled first
TEST_F(GaleraDiscoveryTest, the_members_do_not_decide_the_cluster) {
  const std::vector<std::string> list{"node2:3306", "node4:3306", "node5:3306"};
  sut_.update(kNode2, member("n2", list, synced("cluster-b")), {});
  sut_.update(kNode4, member("n4", list, synced("cluster-b")), {});
  sut_.update(kNode5, member("n5", list, synced("cluster-b")), {});
  sut_.update(kNode1, member("n1", {"node1:3306"}), {});
  EXPECT_EQ(kNode1, writer());
  EXPECT_THAT(sut_.nodes(), ElementsAre(kNode1, kNode2));
}

TEST(GaleraDiscoveryAddresses, a_member_without_an_address_is_skipped) {
  GaleraSelector sut{{kNode1}, {}, 30s, true};
  sut.update(kNode1, member("n1", {"AUTO", "node1:3306", "AUTO"}), {});
  EXPECT_THAT(sut.nodes(), ElementsAre(kNode1));
}

// a member the daemon can't reach changes nothing for the requests
TEST_F(GaleraDiscoveryTest, an_unreachable_member_is_not_used) {
  sut_.update(kNode1, member("n1", kFiveMembers), {});
  sut_.update(kNode2, member("n2", kFiveMembers), {});
  for (const auto &node : {kNode3, kNode4, kNode5})
    sut_.update(node, down(), {});
  EXPECT_TRUE(sut_.snapshot()->complete);
  EXPECT_EQ(kNode1, writer());
  EXPECT_THAT(readers(), ElementsAre(kNode1, kNode2));
}

// the monitor polls the members it finds and stops when they leave
TEST(GaleraDiscoveryMonitor, members_are_polled_while_they_are_listed) {
  FakeCluster cluster;
  cluster.set(kNode1, member("n1", {"node1:3306", "node2:3306"}));
  cluster.set(kNode2, member("n2", {"node1:3306", "node2:3306"}));
  auto opts = options(10ms);
  opts.discover_nodes = true;
  FailoverMonitor sut{{kNode1}, {kNode1}, opts, cluster.probes()};
  sut.start();

  const auto uses_node2 = [](const auto &s) {
    return s.readers == std::vector<Node>{kNode1, kNode2};
  };
  EXPECT_TRUE(uses_node2(*sut.wait_for(uses_node2)));

  cluster.set(kNode1, member("n1", {"node1:3306"}));
  cluster.set(kNode2, down());
  const auto forgot_node2 = [](const auto &s) { return s.nodes.size() == 1; };
  EXPECT_TRUE(forgot_node2(*sut.wait_for(forgot_node2)));
  const auto polls = cluster.polls(kNode2);
  std::this_thread::sleep_for(100ms);
  EXPECT_EQ(polls, cluster.polls(kNode2));

  // and again when it is back, also after a restart of the monitor
  sut.stop();
  sut.reset();
  cluster.set(kNode1, member("n1", {"node1:3306", "node2:3306"}));
  cluster.set(kNode2, member("n2", {"node1:3306", "node2:3306"}));
  sut.start();
  EXPECT_TRUE(uses_node2(*sut.wait_for(uses_node2)));
}
