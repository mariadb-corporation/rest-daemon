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
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "collector/destination_failover.h"
#include "collector/failover_monitor.h"
#include "collector/replication_selector.h"

using namespace testing;
using namespace std::chrono_literals;
using collector::DestinationFailover;
using collector::DestinationProvider;
using collector::FailoverMonitor;
using collector::ReplicationNodeStatus;
using collector::ReplicationSelector;
using Node = ReplicationSelector::Node;

namespace {

const Node kNode1{mysql_harness::TcpDestination{"node1", 3306}};
const Node kNode2{mysql_harness::TcpDestination{"node2", 3306}};
const Node kNode3{mysql_harness::TcpDestination{"node3", 3306}};
const std::vector<Node> kAll{kNode1, kNode2, kNode3};

ReplicationNodeStatus primary(const std::string &position = "0-1-10",
                              int replicas = 2) {
  ReplicationNodeStatus status;
  status.reachable = true;
  status.replicas = replicas;
  status.position = position;
  return status;
}

ReplicationNodeStatus replica(const std::string &position = "0-1-10") {
  ReplicationNodeStatus status;
  status.reachable = true;
  status.read_only = true;
  status.replications = 1;
  status.replicating = true;
  status.position = position;
  return status;
}

// its primary is gone
ReplicationNodeStatus orphan(const std::string &position = "0-1-10") {
  auto status = replica(position);
  status.replicating = false;
  return status;
}

// STOP SLAVE, or a server that was a primary and came back read-only
ReplicationNodeStatus stopped(const std::string &position = "0-1-10") {
  auto status = orphan(position);
  status.replications = 0;
  return status;
}

ReplicationNodeStatus down() {
  ReplicationNodeStatus status;
  status.error = "Can't connect";
  return status;
}

std::string reason_of(const ReplicationSelector &sut, const Node &node) {
  for (const auto &n : sut.snapshot()->nodes)
    if (n.node == node) return n.reason;
  return "not a node";
}

}  // namespace

class ReplicationSelectorTest : public Test {
 public:
  void set(const ReplicationNodeStatus &node1,
           const ReplicationNodeStatus &node2,
           const ReplicationNodeStatus &node3) {
    sut_.update(kNode1, node1, {});
    sut_.update(kNode2, node2, {});
    sut_.update(kNode3, node3, {});
  }

  // every node may become the primary: all are in both lists
  ReplicationSelector sut_{kAll, kAll};
};

TEST_F(ReplicationSelectorTest, writes_to_the_primary_reads_to_the_replicas) {
  set(primary(), replica(), replica());

  const auto snapshot = sut_.snapshot();
  EXPECT_TRUE(snapshot->complete);
  EXPECT_EQ(kNode1, snapshot->writer);
  EXPECT_THAT(snapshot->readers, ElementsAre(kNode2, kNode3));
  EXPECT_FALSE(snapshot->takes_reads(kNode1));
  EXPECT_STREQ("replication", snapshot->mode);
}

// the first primary to answer may be an old one
TEST_F(ReplicationSelectorTest, no_writer_before_every_node_has_answered) {
  sut_.update(kNode1, primary(), {});
  sut_.update(kNode2, replica(), {});
  EXPECT_FALSE(sut_.snapshot()->complete);
  EXPECT_FALSE(sut_.snapshot()->writer);
  EXPECT_THAT(sut_.snapshot()->readers, ElementsAre(kNode2));

  sut_.update(kNode3, down(), {});
  EXPECT_TRUE(sut_.snapshot()->complete);
  EXPECT_EQ(kNode1, sut_.snapshot()->writer);
}

// before the first round of polls is over, a primary with replicas is not
// taken for an old one, whatever the positions polled so far say
TEST_F(ReplicationSelectorTest, a_primary_with_replicas_is_not_an_old_one) {
  sut_.update(kNode1, primary("0-1-10", 2), {});
  sut_.update(kNode2, replica("0-1-11"), {});
  EXPECT_EQ("", reason_of(sut_, kNode1));

  sut_.update(kNode3, replica("0-1-11"), {});
  EXPECT_EQ(kNode1, sut_.snapshot()->writer);
}

TEST_F(ReplicationSelectorTest, the_primary_need_not_be_the_first_node) {
  set(replica(), primary("0-2-10"), replica());
  EXPECT_EQ(kNode2, sut_.snapshot()->writer);
  EXPECT_THAT(sut_.snapshot()->readers, ElementsAre(kNode1, kNode3));
}

TEST_F(ReplicationSelectorTest, an_old_primary_that_returns_is_not_used) {
  set(down(), primary("0-2-20"), replica("0-2-20"));
  ASSERT_EQ(kNode2, sut_.snapshot()->writer);

  // node 1 is back as it went down: not read-only, at its old position
  sut_.update(kNode1, primary("0-1-7", 0), {});
  EXPECT_EQ(kNode2, sut_.snapshot()->writer);
  EXPECT_THAT(sut_.snapshot()->readers, ElementsAre(kNode3));
  EXPECT_THAT(reason_of(sut_, kNode1), HasSubstr("second primary"));

  // someone makes it a replica
  sut_.update(kNode1, replica("0-2-20"), {});
  EXPECT_EQ(kNode2, sut_.snapshot()->writer);
  EXPECT_THAT(sut_.snapshot()->readers, ElementsAre(kNode1, kNode3));
  EXPECT_EQ("", reason_of(sut_, kNode1));
}

// the daemon started while the primary didn't answer
TEST_F(ReplicationSelectorTest, an_old_primary_gives_the_writes_back) {
  set(primary("0-1-7", 0), down(), down());
  ASSERT_EQ(kNode1, sut_.snapshot()->writer);

  sut_.update(kNode3, replica("0-2-20"), {});
  sut_.update(kNode2, primary("0-2-20", 1), {});
  EXPECT_EQ(kNode2, sut_.snapshot()->writer);
  EXPECT_THAT(reason_of(sut_, kNode1), HasSubstr("second primary"));
  EXPECT_THAT(sut_.snapshot()->readers, ElementsAre(kNode3));
}

TEST_F(ReplicationSelectorTest, follows_a_promotion) {
  set(primary(), replica(), replica());

  // the old primary is made read-only first
  sut_.update(kNode1, stopped("0-1-12"), {});
  EXPECT_FALSE(sut_.snapshot()->writer);
  EXPECT_THAT(sut_.snapshot()->readers, ElementsAre(kNode2, kNode3));

  sut_.update(kNode2, primary("0-1-12", 0), {});
  EXPECT_EQ(kNode2, sut_.snapshot()->writer);
  EXPECT_THAT(sut_.snapshot()->readers, ElementsAre(kNode3));

  sut_.update(kNode1, replica("0-2-13"), {});
  sut_.update(kNode3, replica("0-2-13"), {});
  EXPECT_EQ(kNode2, sut_.snapshot()->writer);
  EXPECT_THAT(sut_.snapshot()->readers, ElementsAre(kNode1, kNode3));
}

TEST_F(ReplicationSelectorTest, no_writes_when_the_primary_is_gone) {
  set(primary(), replica(), replica());

  sut_.update(kNode1, down(), {});
  sut_.update(kNode2, orphan(), {});
  sut_.update(kNode3, orphan(), {});
  EXPECT_FALSE(sut_.snapshot()->writer);
  // old data is what there is
  EXPECT_THAT(sut_.snapshot()->readers, ElementsAre(kNode2, kNode3));
  EXPECT_EQ("Can't connect", reason_of(sut_, kNode1));
}

// the writer died after an old primary had come back: that one lacks what
// the replicas have
TEST_F(ReplicationSelectorTest, an_old_primary_does_not_take_over) {
  set(primary("0-1-7", 0), primary("0-2-20", 1), replica("0-2-20"));
  ASSERT_EQ(kNode2, sut_.snapshot()->writer);

  sut_.update(kNode2, down(), {});
  sut_.update(kNode3, orphan("0-2-20"), {});
  EXPECT_FALSE(sut_.snapshot()->writer);
  EXPECT_THAT(reason_of(sut_, kNode1), HasSubstr("has transactions it lacks"));
  EXPECT_THAT(sut_.snapshot()->readers, ElementsAre(kNode3));

  // the replica is promoted
  sut_.update(kNode3, primary("0-2-20", 0), {});
  EXPECT_EQ(kNode3, sut_.snapshot()->writer);
  EXPECT_THAT(reason_of(sut_, kNode1), HasSubstr("second primary"));
}

TEST_F(ReplicationSelectorTest, of_two_primaries_the_one_with_replicas) {
  set(primary("0-1-30", 0), primary("0-2-20", 1), replica("0-2-20"));
  EXPECT_EQ(kNode2, sut_.snapshot()->writer);
}

TEST_F(ReplicationSelectorTest, of_two_primaries_the_newer_then_the_first) {
  set(primary("0-1-7", 0), primary("0-2-20", 0), down());
  EXPECT_EQ(kNode2, sut_.snapshot()->writer);

  ReplicationSelector same{kAll, kAll};
  same.update(kNode1, primary("0-1-20", 0), {});
  same.update(kNode2, primary("0-2-20", 0), {});
  same.update(kNode3, down(), {});
  EXPECT_EQ(kNode1, same.snapshot()->writer);
}

// a replica restarted without read_only in its configuration
TEST_F(ReplicationSelectorTest, a_replica_that_is_not_read_only_is_a_replica) {
  auto writable = replica();
  writable.read_only = false;
  set(primary(), writable, replica());
  EXPECT_EQ(kNode1, sut_.snapshot()->writer);
  EXPECT_THAT(sut_.snapshot()->readers, ElementsAre(kNode2, kNode3));

  sut_.update(kNode1, down(), {});
  EXPECT_FALSE(sut_.snapshot()->writer);
}

TEST_F(ReplicationSelectorTest, a_replica_that_does_not_replicate_is_last) {
  set(primary(), replica(), stopped("0-1-3"));
  EXPECT_THAT(sut_.snapshot()->readers, ElementsAre(kNode2));

  sut_.update(kNode2, down(), {});
  EXPECT_THAT(sut_.snapshot()->readers, ElementsAre(kNode3));

  // then the primary
  sut_.update(kNode3, down(), {});
  EXPECT_THAT(sut_.snapshot()->readers, IsEmpty());
  EXPECT_TRUE(sut_.snapshot()->takes_reads(kNode1));
}

TEST_F(ReplicationSelectorTest, the_lists_say_what_a_node_may_do) {
  ReplicationSelector sut{{kNode1}, {kNode2, kNode3}};
  sut.update(kNode1, primary(), {});
  sut.update(kNode2, replica(), {});
  sut.update(kNode3, replica(), {});
  EXPECT_EQ(kNode1, sut.snapshot()->writer);
  EXPECT_THAT(sut.snapshot()->readers, ElementsAre(kNode2, kNode3));

  // node 2 is promoted: it is not in the list for writes
  sut.update(kNode1, down(), {});
  sut.update(kNode2, primary("0-2-11", 1), {});
  EXPECT_FALSE(sut.snapshot()->writer);
  EXPECT_THAT(sut.snapshot()->readers, ElementsAre(kNode2, kNode3));
}

namespace {

using Clock = ReplicationSelector::Clock;

std::optional<std::chrono::milliseconds> lag_of(const ReplicationSelector &sut,
                                                const Node &node) {
  for (const auto &n : sut.snapshot()->nodes)
    if (n.node == node) return n.lag;
  return {};
}

}  // namespace

// replicas may be 10 s behind; a promotion is waited for for 5 s
class ReplicationLagTest : public Test {
 public:
  // the polls of one round, `seconds` after the start
  void poll(int seconds, const std::string &writer_position,
            const std::string &replica2, const std::string &replica3) {
    const auto now = start_ + std::chrono::seconds{seconds};
    sut_.update(kNode1, primary(writer_position), now);
    sut_.update(kNode2, replica(replica2), now);
    sut_.update(kNode3, replica(replica3), now);
  }

  const Clock::time_point start_{Clock::now()};
  ReplicationSelector sut_{kAll, kAll, 10s, 5s};
};

TEST_F(ReplicationLagTest, a_replica_in_step_is_not_behind) {
  poll(0, "0-1-10", "0-1-10", "0-1-10");
  poll(1, "0-1-20", "0-1-20", "0-1-20");
  EXPECT_EQ(0ms, lag_of(sut_, kNode2));
  EXPECT_THAT(sut_.snapshot()->readers, ElementsAre(kNode2, kNode3));
  // the writer has none
  EXPECT_FALSE(lag_of(sut_, kNode1));
}

TEST_F(ReplicationLagTest, a_replica_behind_by_more_takes_no_reads) {
  poll(0, "0-1-10", "0-1-10", "0-1-10");
  // node 3 stops getting the writes of second 1 and later
  for (int second = 1; second <= 10; ++second)
    poll(second, "0-1-" + std::to_string(10 + second * 10),
         "0-1-" + std::to_string(10 + second * 10), "0-1-10");
  // it lacks what the writer had at second 1: 9 s
  EXPECT_EQ(9s, lag_of(sut_, kNode3));
  EXPECT_THAT(sut_.snapshot()->readers, ElementsAre(kNode2, kNode3));

  poll(12, "0-1-130", "0-1-130", "0-1-10");
  EXPECT_EQ(11s, lag_of(sut_, kNode3));
  EXPECT_THAT(sut_.snapshot()->readers, ElementsAre(kNode2));

  // it catches up
  poll(13, "0-1-140", "0-1-140", "0-1-140");
  EXPECT_EQ(0ms, lag_of(sut_, kNode3));
  EXPECT_THAT(sut_.snapshot()->readers, ElementsAre(kNode2, kNode3));
}

// a replica that is a little behind all the time is not far behind
TEST_F(ReplicationLagTest, a_replica_that_trails_by_a_poll_stays) {
  poll(0, "0-1-10", "0-1-10", "0-1-10");
  for (int second = 1; second <= 60; ++second)
    poll(second, "0-1-" + std::to_string(10 + second * 10),
         "0-1-" + std::to_string(10 + second * 10),
         "0-1-" + std::to_string(second * 10));
  EXPECT_EQ(0s, lag_of(sut_, kNode3));
  EXPECT_THAT(sut_.snapshot()->readers, ElementsAre(kNode2, kNode3));
}

// the writer had nothing to write for an hour: a replica that lacks its
// last transaction is behind by that hour, not by nothing
TEST_F(ReplicationLagTest, an_idle_writer_does_not_hide_an_old_replica) {
  poll(0, "0-1-10", "0-1-10", "0-1-5");
  poll(3600, "0-1-10", "0-1-10", "0-1-5");
  EXPECT_EQ(3600s, lag_of(sut_, kNode3));
  EXPECT_THAT(sut_.snapshot()->readers, ElementsAre(kNode2));

  // and it stays behind when the writer writes again
  poll(3601, "0-1-11", "0-1-11", "0-1-5");
  poll(3620, "0-1-12", "0-1-12", "0-1-5");
  EXPECT_GT(*lag_of(sut_, kNode3), 10s);
  EXPECT_THAT(sut_.snapshot()->readers, ElementsAre(kNode2));
}

// Slave_running is the default connection's: a replica over a named one
// has it OFF. With a limit, that it keeps up with the writer shows that it
// replicates.
TEST_F(ReplicationLagTest, a_replica_over_a_named_connection_takes_reads) {
  const auto round = [this](int seconds, const std::string &writer_position,
                            const std::string &named) {
    const auto now = start_ + std::chrono::seconds{seconds};
    sut_.update(kNode1, primary(writer_position), now);
    sut_.update(kNode2, replica(writer_position), now);
    // as orphan(): Slaves_running 1, Slave_running OFF
    sut_.update(kNode3, orphan(named), now);
  };
  round(0, "0-1-10", "0-1-10");
  round(1, "0-1-20", "0-1-20");
  EXPECT_EQ(0ms, lag_of(sut_, kNode3));
  EXPECT_THAT(sut_.snapshot()->readers, ElementsAre(kNode2, kNode3));

  // and when it doesn't keep up, it is behind like any other
  round(12, "0-1-30", "0-1-20");
  round(24, "0-1-40", "0-1-20");
  EXPECT_THAT(sut_.snapshot()->readers, ElementsAre(kNode2));
}

// Without a writer no lag is measured: what was found of a replica over a
// named connection stays, as it does for the others. One that was behind
// takes no reads while the one that kept up does.
TEST_F(ReplicationLagTest, a_named_replica_keeps_its_verdict_without_writer) {
  const auto round = [this](int seconds, const ReplicationNodeStatus &writer,
                            const std::string &in_step) {
    const auto now = start_ + std::chrono::seconds{seconds};
    sut_.update(kNode1, writer, now);
    sut_.update(kNode2, orphan(in_step), now);
    sut_.update(kNode3, orphan("0-1-10"), now);
  };
  round(0, primary("0-1-10"), "0-1-10");
  round(1, primary("0-1-20"), "0-1-20");
  round(12, primary("0-1-30"), "0-1-30");
  round(24, primary("0-1-40"), "0-1-40");
  ASSERT_THAT(sut_.snapshot()->readers, ElementsAre(kNode2));

  // the primary dies
  round(25, down(), "0-1-40");
  ASSERT_FALSE(sut_.snapshot()->writer);
  EXPECT_FALSE(lag_of(sut_, kNode2));
  EXPECT_THAT(sut_.snapshot()->readers, ElementsAre(kNode2));
}

// without a limit nothing is measured, and Slave_running is all there is
TEST_F(ReplicationSelectorTest, without_a_limit_a_named_connection_comes_last) {
  ReplicationSelector sut{kAll, kAll};
  const auto now = Clock::now();
  sut.update(kNode1, primary(), now);
  sut.update(kNode2, replica(), now);
  sut.update(kNode3, orphan(), now);
  EXPECT_THAT(sut.snapshot()->readers, ElementsAre(kNode2));
}

// the new writer's positions say nothing of how far behind a replica was
TEST_F(ReplicationLagTest, a_promotion_does_not_clear_who_is_behind) {
  poll(0, "0-1-10", "0-1-10", "0-1-5");
  poll(20, "0-1-10", "0-1-10", "0-1-5");
  ASSERT_THAT(sut_.snapshot()->readers, ElementsAre(kNode2));

  // node 2 is made the primary
  const auto now = start_ + 21s;
  sut_.update(kNode1, replica("0-1-10"), now);
  sut_.update(kNode2, primary("0-2-11", 2), now);
  sut_.update(kNode3, replica("0-1-5"), now + 1s);
  EXPECT_EQ(kNode2, sut_.snapshot()->writer);
  EXPECT_THAT(sut_.snapshot()->readers, ElementsAre(kNode1));

  // until it has what the new writer had
  sut_.update(kNode3, replica("0-2-11"), now + 2s);
  EXPECT_THAT(sut_.snapshot()->readers, ElementsAre(kNode1, kNode3));
}

// the writer is gone for a moment: what was known of the replicas stays
TEST_F(ReplicationLagTest, without_a_writer_the_verdict_stays) {
  poll(0, "0-1-10", "0-1-10", "0-1-5");
  poll(20, "0-1-10", "0-1-10", "0-1-5");
  sut_.update(kNode1, down(), start_ + 21s);
  sut_.update(kNode3, replica("0-1-5"), start_ + 22s);
  EXPECT_THAT(sut_.snapshot()->readers, ElementsAre(kNode2));
}

// a replica is behind as of its own poll, not as of the polls of the others
// that come before its next one
TEST_F(ReplicationLagTest, the_polls_of_other_nodes_do_not_age_a_replica) {
  poll(0, "0-1-10", "0-1-10", "0-1-10");
  sut_.update(kNode1, primary("0-1-20"), start_ + 15s);
  sut_.update(kNode1, primary("0-1-20"), start_ + 27s);
  EXPECT_EQ(0s, lag_of(sut_, kNode2));
  EXPECT_THAT(sut_.snapshot()->readers, ElementsAre(kNode2, kNode3));
}

// a replica that is behind and doesn't answer for a moment is still behind
TEST_F(ReplicationLagTest, a_replica_that_was_gone_keeps_the_verdict) {
  poll(0, "0-1-10", "0-1-10", "0-1-5");
  poll(20, "0-1-10", "0-1-10", "0-1-5");
  ASSERT_THAT(sut_.snapshot()->readers, ElementsAre(kNode2));
  // the writer's positions start anew
  sut_.update(kNode1, down(), start_ + 21s);
  sut_.update(kNode1, primary("0-1-10"), start_ + 22s);
  sut_.update(kNode3, down(), start_ + 23s);
  sut_.update(kNode3, replica("0-1-5"), start_ + 24s);
  EXPECT_THAT(sut_.snapshot()->readers, ElementsAre(kNode2));
}

TEST_F(ReplicationLagTest, replicas_that_are_all_behind_still_take_reads) {
  poll(0, "0-1-10", "0-1-5", "0-1-5");
  poll(20, "0-1-10", "0-1-5", "0-1-5");
  EXPECT_THAT(sut_.snapshot()->readers, ElementsAre(kNode2, kNode3));
}

TEST_F(ReplicationSelectorTest, without_a_limit_no_lag_is_measured) {
  set(primary("0-1-10"), replica("0-1-5"), replica("0-1-10"));
  EXPECT_FALSE(sut_.snapshot()->nodes[1].lag);
  EXPECT_THAT(sut_.snapshot()->readers, ElementsAre(kNode2, kNode3));
}

TEST_F(ReplicationLagTest, a_promotion_is_waited_for) {
  poll(0, "0-1-10", "0-1-10", "0-1-10");
  EXPECT_FALSE(sut_.snapshot()->awaiting_writer);

  // the primary is made read-only: a promotion begins
  sut_.update(kNode1, stopped("0-1-10"), start_ + 1s);
  EXPECT_FALSE(sut_.snapshot()->writer);
  EXPECT_TRUE(sut_.snapshot()->awaiting_writer);

  sut_.update(kNode2, primary("0-1-10", 0), start_ + 2s);
  EXPECT_EQ(kNode2, sut_.snapshot()->writer);
  EXPECT_FALSE(sut_.snapshot()->awaiting_writer);
}

TEST_F(ReplicationLagTest, a_promotion_that_does_not_come_is_given_up) {
  poll(0, "0-1-10", "0-1-10", "0-1-10");
  sut_.update(kNode1, stopped("0-1-10"), start_ + 1s);
  sut_.update(kNode2, replica("0-1-10"), start_ + 5s);
  EXPECT_TRUE(sut_.snapshot()->awaiting_writer);
  sut_.update(kNode2, replica("0-1-10"), start_ + 6s);
  EXPECT_FALSE(sut_.snapshot()->awaiting_writer);
}

// nobody promotes a replica the moment the primary dies
TEST_F(ReplicationLagTest, a_primary_that_died_is_not_waited_for) {
  poll(0, "0-1-10", "0-1-10", "0-1-10");
  sut_.update(kNode1, down(), start_ + 1s);
  EXPECT_FALSE(sut_.snapshot()->writer);
  EXPECT_FALSE(sut_.snapshot()->awaiting_writer);
}

TEST_F(ReplicationSelectorTest, the_status_names_what_a_node_is) {
  set(primary(), replica(), down());
  const auto json = sut_.snapshot()->to_json();
  EXPECT_THAT(json, HasSubstr(R"("mode":"replication")"));
  EXPECT_THAT(json, HasSubstr(R"("state":"primary")"));
  EXPECT_THAT(json, HasSubstr(R"("state":"replica")"));
  EXPECT_THAT(json, HasSubstr(R"("state":"unusable")"));
  EXPECT_THAT(json, HasSubstr(R"("writer":"node1:3306")"));
  EXPECT_THAT(json, HasSubstr(R"("position":"0-1-10")"));
  EXPECT_THAT(json, Not(HasSubstr("lagSeconds")));

  ReplicationSelector limited{kAll, kAll, 10s, 5s};
  const auto now = ReplicationSelector::Clock::now();
  limited.update(kNode1, primary(), now);
  limited.update(kNode2, replica("0-1-5"), now);
  limited.update(kNode3, replica(), now);
  // the writer's position is known since the first round was over
  limited.update(kNode2, replica("0-1-5"), now + 2s);
  EXPECT_THAT(limited.snapshot()->to_json(), HasSubstr(R"("lagSeconds":2.0)"));
  EXPECT_THAT(limited.snapshot()->to_json(), HasSubstr(R"("lagSeconds":0.0)"));
}

namespace {

class FakeServers {
 public:
  void set(const Node &node, const ReplicationNodeStatus &status) {
    std::lock_guard lock{mutex_};
    status_[node.str()] = status;
  }

  FailoverMonitor::ProbeFactory probes() {
    return [this](const Node &node) {
      class Probe : public collector::FailoverNodeProbe {
       public:
        Probe(FakeServers *servers, const Node &node)
            : servers_{servers}, node_{node} {}
        collector::FailoverNodeStatus check() override {
          std::lock_guard lock{servers_->mutex_};
          return servers_->status_[node_.str()];
        }

       private:
        FakeServers *servers_;
        Node node_;
      };
      return std::make_unique<Probe>(this, node);
    };
  }

 private:
  std::mutex mutex_;
  std::map<std::string, ReplicationNodeStatus> status_;
};

}  // namespace

class ReplicationMonitorTest : public Test {
 public:
  void SetUp() override {
    servers_.set(kNode1, primary());
    servers_.set(kNode2, replica());
    servers_.set(kNode3, replica());

    FailoverMonitor::Options options;
    options.check_interval = 10ms;
    options.check_timeout = 1s;
    options.mode = FailoverMonitor::Mode::kReplication;
    sut_ = std::make_shared<FailoverMonitor>(kAll, kAll, options,
                                             servers_.probes());
    rw_ = std::make_unique<DestinationFailover>(
        sut_, DestinationFailover::Role::kReadWrite, mrs::SslConfiguration{});
    ro_ = std::make_unique<DestinationFailover>(
        sut_, DestinationFailover::Role::kReadOnly, mrs::SslConfiguration{});
  }

  FakeServers servers_;
  std::shared_ptr<FailoverMonitor> sut_;
  std::unique_ptr<DestinationFailover> rw_;
  std::unique_ptr<DestinationFailover> ro_;
};

TEST_F(ReplicationMonitorTest, connections_follow_a_promotion) {
  sut_->start();
  EXPECT_EQ(kNode1, rw_->get_node(DestinationProvider::kNoWait));
  EXPECT_NE(kNode1, ro_->get_node(DestinationProvider::kNoWait));
  EXPECT_TRUE(rw_->is_node_supported(kNode1));

  servers_.set(kNode1, down());
  servers_.set(kNode2, primary("0-2-11", 1));
  const auto snapshot =
      sut_->wait_for([](const auto &s) { return s.writer == kNode2; });
  EXPECT_EQ(kNode2, snapshot->writer);
  EXPECT_EQ(kNode2, rw_->get_node(DestinationProvider::kNoWait));
  EXPECT_FALSE(rw_->is_node_supported(kNode1));
  EXPECT_EQ(kNode3, ro_->get_node(DestinationProvider::kNoWait));
}

// every node has answered and none takes writes, but the old primary was
// made read-only a moment ago: the request waits for the new one
TEST_F(ReplicationMonitorTest, a_write_waits_through_a_promotion) {
  sut_->start();
  ASSERT_EQ(kNode1, rw_->get_node(DestinationProvider::kNoWait));

  servers_.set(kNode1, stopped());
  ASSERT_TRUE(sut_->wait_for([](const auto &s) { return s.awaiting_writer; })
                  ->awaiting_writer);
  std::thread promotion{[this] {
    std::this_thread::sleep_for(100ms);
    servers_.set(kNode2, primary("0-2-11", 0));
  }};
  EXPECT_EQ(kNode2, rw_->get_node(DestinationProvider::kNoWait));
  promotion.join();
}

// A write was refused by the primary, which was made read-only a moment
// ago: the request that runs again must not get the same server.
TEST_F(ReplicationMonitorTest, a_reported_writer_is_looked_at_first) {
  // polls so far apart that only the report brings the next one
  FailoverMonitor::Options options;
  options.check_interval = 1h;
  options.check_timeout = 1s;
  options.mode = FailoverMonitor::Mode::kReplication;
  sut_ =
      std::make_shared<FailoverMonitor>(kAll, kAll, options, servers_.probes());
  rw_ = std::make_unique<DestinationFailover>(
      sut_, DestinationFailover::Role::kReadWrite, mrs::SslConfiguration{});
  sut_->start();
  ASSERT_EQ(kNode1, rw_->get_node(DestinationProvider::kNoWait));

  servers_.set(kNode1, stopped());
  // nothing was polled since
  ASSERT_EQ(kNode1, sut_->snapshot()->writer);

  rw_->report_failure(kNode1);
  rw_->wait_for_reported();
  EXPECT_FALSE(sut_->snapshot()->writer);
  EXPECT_TRUE(sut_->snapshot()->awaiting_writer);
}

// A replica that died is reported too, and its poll takes the check
// timeout: the write that runs again waits for the writer's poll only.
TEST_F(ReplicationMonitorTest, a_reported_replica_is_not_waited_for) {
  // the poll of node 3 doesn't return while `held` is set
  struct Hold {
    std::mutex mutex;
    std::condition_variable released;
    bool held{false};
  } hold;
  class HeldProbe : public collector::FailoverNodeProbe {
   public:
    HeldProbe(std::unique_ptr<collector::FailoverNodeProbe> probe, Hold *hold)
        : probe_{std::move(probe)}, hold_{hold} {}
    collector::FailoverNodeStatus check() override {
      std::unique_lock lock{hold_->mutex};
      hold_->released.wait(lock, [this] { return !hold_->held; });
      return probe_->check();
    }

   private:
    std::unique_ptr<collector::FailoverNodeProbe> probe_;
    Hold *hold_;
  };
  const auto release = [&hold] {
    {
      std::lock_guard lock{hold.mutex};
      hold.held = false;
    }
    hold.released.notify_all();
  };

  FailoverMonitor::Options options;
  options.check_interval = 1h;
  options.check_timeout = 1s;
  options.mode = FailoverMonitor::Mode::kReplication;
  sut_ = std::make_shared<FailoverMonitor>(
      kAll, kAll, options,
      [&hold, probes = servers_.probes()](
          const Node &node) -> std::unique_ptr<collector::FailoverNodeProbe> {
        if (node == kNode3)
          return std::make_unique<HeldProbe>(probes(node), &hold);
        return probes(node);
      });
  rw_ = std::make_unique<DestinationFailover>(
      sut_, DestinationFailover::Role::kReadWrite, mrs::SslConfiguration{});
  sut_->start();
  ASSERT_EQ(kNode1, rw_->get_node(DestinationProvider::kNoWait));

  {
    std::lock_guard lock{hold.mutex};
    hold.held = true;
  }
  rw_->report_failure(kNode3);
  servers_.set(kNode1, stopped());
  rw_->report_failure(kNode1);
  rw_->wait_for_reported();
  EXPECT_FALSE(sut_->snapshot()->writer);

  release();
  sut_->stop();
}

TEST_F(ReplicationMonitorTest, the_observer_gets_the_positions) {
  std::mutex mutex;
  std::map<std::string, std::string> positions;
  sut_->set_position_observer(
      [&](const Node &node, const std::string &position) {
        std::lock_guard lock{mutex};
        positions[node.str()] = position;
      });
  servers_.set(kNode3, down());
  sut_->start();
  sut_->wait_for([](const auto &s) { return s.complete; });
  sut_->stop();

  EXPECT_EQ("0-1-10", positions["node1:3306"]);
  EXPECT_EQ("0-1-10", positions["node2:3306"]);
  // a node that doesn't answer has none
  EXPECT_EQ(0u, positions.count("node3:3306"));
}
