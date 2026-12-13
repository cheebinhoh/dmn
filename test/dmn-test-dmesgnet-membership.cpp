/**
 * Copyright © 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-test-dmesgnet-membership.cpp
 * @brief Exercise DMesgNet incarnation tracking and membership liveness.
 */

#include "dmn-dmesgnet.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace {

class TestIo final : public dmn::Dmn_Io<std::string> {
public:
  auto read() -> std::optional<std::string> override {
    std::unique_lock lock{m_mutex};
    ++m_read_entries;
    m_changed.notify_all();
    m_changed.wait(lock, [this] { return m_stopped || !m_input.empty(); });
    if (m_stopped && m_input.empty()) {
      return std::nullopt;
    }

    auto value{std::move(m_input.front())};
    m_input.pop_front();
    ++m_completed;
    m_changed.notify_all();

    return value;
  }

  void write(const std::string &value) override {
    std::lock_guard lock{m_mutex};
    m_output.push_back(value);
    m_changed.notify_all();
  }

  void write(std::string &&value) override { write(value); }

  void shutdown() override {
    std::lock_guard lock{m_mutex};
    m_stopped = true;
    m_changed.notify_all();
  }

  void deliver(std::string value) {
    std::lock_guard lock{m_mutex};
    m_input.push_back(std::move(value));
    m_changed.notify_all();
  }

  auto waitUntilProcessed(std::uint64_t completed) -> bool {
    std::unique_lock lock{m_mutex};

    return m_changed.wait_for(lock, std::chrono::seconds{3}, [&] {
      return m_completed >= completed && m_read_entries > m_completed;
    });
  }

  auto writeCount() -> std::size_t {
    std::lock_guard lock{m_mutex};

    return m_output.size();
  }

  auto selfIncarnation() -> std::uint64_t {
    std::unique_lock lock{m_mutex};
    m_changed.wait_for(lock, std::chrono::seconds{3},
                       [&] { return latestSelfLocked() != nullptr; });
    const auto *self{latestSelfLocked()};

    return self == nullptr ? 0 : self->incarnation();
  }

  auto selfTimestamp() -> google::protobuf::Timestamp {
    std::unique_lock lock{m_mutex};
    m_changed.wait_for(lock, std::chrono::seconds{3},
                       [&] { return latestSelfLocked() != nullptr; });
    const auto *self{latestSelfLocked()};

    return self == nullptr ? google::protobuf::Timestamp{}
                           : self->initializedtimestamp();
  }

  auto
  peer(const std::string &identifier) -> std::optional<dmn::DMesgSysNodePb> {
    std::unique_lock lock{m_mutex};
    m_changed.wait_for(lock, std::chrono::seconds{3},
                       [&] { return latestSysLocked() != nullptr; });
    const auto *sys{latestSysLocked()};
    if (sys == nullptr) {
      return std::nullopt;
    }

    for (const auto &node : sys->nodelist()) {
      if (node.identifier() == identifier) {
        return node;
      }
    }

    return std::nullopt;
  }

private:
  auto latestSysLocked() const -> const dmn::DMesgSysPb * {
    for (auto iterator{m_output.rbegin()}; iterator != m_output.rend();
         ++iterator) {
      dmn::DMesgPb message;
      if (message.ParseFromString(*iterator) &&
          message.type() == dmn::DMesgTypePb::sys && message.has_body() &&
          message.body().has_sys() && message.body().sys().has_self()) {
        m_latest = message;

        return &m_latest.body().sys();
      }
    }

    return nullptr;
  }

  auto latestSelfLocked() const -> const dmn::DMesgSysNodePb * {
    const auto *sys{latestSysLocked()};

    return sys == nullptr ? nullptr : &sys->self();
  }

  mutable dmn::DMesgPb m_latest;
  std::mutex m_mutex;
  std::condition_variable m_changed;
  std::deque<std::string> m_input;
  std::deque<std::string> m_output;
  std::uint64_t m_read_entries{};
  std::uint64_t m_completed{};
  bool m_stopped{};
};

class ManualHeartbeat final : public dmn::Dmn_DMesgNet::Heartbeat {
public:
  explicit ManualHeartbeat(std::function<void()> tick)
      : m_tick{std::move(tick)} {}

  void tick() { m_tick(); }

private:
  std::function<void()> m_tick;
};

struct Node {
  std::shared_ptr<TestIo> input{std::make_shared<TestIo>()};
  std::shared_ptr<TestIo> output{std::make_shared<TestIo>()};
  ManualHeartbeat *clock{};
  std::unique_ptr<dmn::Dmn_DMesgNet> node;
  std::uint64_t completed{};

  explicit Node(dmn::Dmn_DMesgNet::Options options = {}) {
    options.m_heartbeat_factory = [this](std::function<void()> tick) {
      auto timer{std::make_unique<ManualHeartbeat>(std::move(tick))};
      clock = timer.get();

      return timer;
    };
    node = std::make_unique<dmn::Dmn_DMesgNet>("node-m", input, output,
                                               std::move(options));
    const auto deadline{std::chrono::steady_clock::now() +
                        std::chrono::seconds{3}};
    while (output->writeCount() == 0 &&
           std::chrono::steady_clock::now() < deadline) {
      node->addExecTaskWithWait([] {})->wait();
    }
  }
};

auto serialize(const dmn::DMesgPb &message) -> std::string {
  std::string payload;
  EXPECT_TRUE(message.SerializeToString(&payload));

  return payload;
}

void sync(dmn::Dmn_DMesgNet &node) {
  node.addExecTaskWithWait([] {})->wait();
}

void advance(Node &node, int ticks = 1) {
  for (int tick{0}; tick < ticks; ++tick) {
    const auto before{node.output->writeCount()};
    node.clock->tick();
    const auto deadline{std::chrono::steady_clock::now() +
                        std::chrono::seconds{3}};
    while (node.output->writeCount() == before &&
           std::chrono::steady_clock::now() < deadline) {
      sync(*node.node);
    }
    ASSERT_GT(node.output->writeCount(), before);
  }
}

void elect(Node &node) {
  advance(node, DMN_DMESGNET_MASTERPENDING_MAX_COUNTER);
  ASSERT_TRUE(node.node->getStatus().m_ready);
}

auto juniorTimestamp(Node &node) -> google::protobuf::Timestamp {
  auto timestamp{node.output->selfTimestamp()};
  timestamp.set_seconds(timestamp.seconds() + 1);

  return timestamp;
}

auto peerMessage(
    Node &node, const std::string &identifier, dmn::DMesgStatePb state,
    std::optional<std::uint64_t> incarnation = std::nullopt) -> dmn::DMesgPb {
  const auto timestamp{juniorTimestamp(node)};
  dmn::DMesgPb message;
  message.set_type(dmn::DMesgTypePb::sys);
  message.set_topic(dmn::kDMesgSysIdentifier);
  auto *self{message.mutable_body()->mutable_sys()->mutable_self()};
  self->set_identifier(identifier);
  self->set_state(state);
  if (state == dmn::DMesgStatePb::Ready) {
    self->set_masteridentifier(identifier);
  }
  if (incarnation.has_value()) {
    self->set_incarnation(*incarnation);
  }
  *self->mutable_initializedtimestamp() = timestamp;
  *self->mutable_updatedtimestamp() = timestamp;

  return message;
}

void deliver(Node &node, const dmn::DMesgPb &message) {
  node.input->deliver(serialize(message));
  ++node.completed;
  ASSERT_TRUE(node.input->waitUntilProcessed(node.completed));
  sync(*node.node);
}

TEST(DmnDmesgNetMembershipTest, LocalIncarnationIsNonzeroAndStable) {
  Node node;
  sync(*node.node);
  sync(*node.node);
  const auto incarnation{node.output->selfIncarnation()};
  EXPECT_NE(incarnation, 0U);

  advance(node);
  EXPECT_EQ(node.output->selfIncarnation(), incarnation);
}

TEST(DmnDmesgNetMembershipTest, JoinTracksPeerAndCountsReplay) {
  Node node;
  elect(node);
  deliver(node,
          peerMessage(node, "node-a", dmn::DMesgStatePb::MasterPending, 4));

  EXPECT_EQ(node.node->getStatus().m_incarnation_changes, 0U);
  EXPECT_EQ(node.node->getStatus().m_replays_sent, 1U);
  advance(node);
  const auto peer{node.output->peer("node-a")};
  ASSERT_TRUE(peer.has_value());
  EXPECT_EQ(peer->incarnation(), 4U);
  EXPECT_EQ(peer->state(), dmn::DMesgStatePb::MasterPending);
}

TEST(DmnDmesgNetMembershipTest, RejoinResetsLivenessAndCountsChange) {
  Node node;
  elect(node);
  deliver(node,
          peerMessage(node, "node-a", dmn::DMesgStatePb::MasterPending, 4));
  advance(node, 9);
  EXPECT_EQ(node.node->getStatus().m_peers_suspected, 0U);

  deliver(node, peerMessage(node, "node-a", dmn::DMesgStatePb::Ready, 9));
  EXPECT_EQ(node.node->getStatus().m_incarnation_changes, 1U);
  EXPECT_EQ(node.node->getStatus().m_replays_sent, 2U);

  advance(node, 9);
  EXPECT_EQ(node.node->getStatus().m_peers_suspected, 0U);
  const auto reset{node.output->peer("node-a")};
  ASSERT_TRUE(reset.has_value());
  EXPECT_EQ(reset->incarnation(), 9U);
  EXPECT_EQ(reset->state(), dmn::DMesgStatePb::Ready);

  advance(node);
  EXPECT_EQ(node.node->getStatus().m_peers_suspected, 1U);
  EXPECT_TRUE(node.output->peer("node-a").has_value());
}

TEST(DmnDmesgNetMembershipTest, SupersededPairDoesNotFlapCurrentRecord) {
  Node node;
  elect(node);
  deliver(node,
          peerMessage(node, "node-a", dmn::DMesgStatePb::MasterPending, 11));
  deliver(node, peerMessage(node, "node-a", dmn::DMesgStatePb::Ready, 22));
  deliver(node,
          peerMessage(node, "node-a", dmn::DMesgStatePb::MasterPending, 11));

  EXPECT_EQ(node.node->getStatus().m_incarnation_changes, 1U);
  EXPECT_EQ(node.node->getStatus().m_replays_sent, 2U);
  advance(node);
  const auto peer{node.output->peer("node-a")};
  ASSERT_TRUE(peer.has_value());
  EXPECT_EQ(peer->incarnation(), 22U);
  EXPECT_EQ(peer->state(), dmn::DMesgStatePb::Ready);
}

TEST(DmnDmesgNetMembershipTest, DestroyedRecreationDoesNotReplay) {
  Node node;
  elect(node);
  deliver(node,
          peerMessage(node, "node-a", dmn::DMesgStatePb::MasterPending, 5));
  EXPECT_EQ(node.node->getStatus().m_replays_sent, 1U);

  deliver(node, peerMessage(node, "node-a", dmn::DMesgStatePb::Destroyed, 5));
  advance(node);
  EXPECT_FALSE(node.output->peer("node-a").has_value());

  deliver(node,
          peerMessage(node, "node-a", dmn::DMesgStatePb::MasterPending, 5));
  EXPECT_EQ(node.node->getStatus().m_replays_sent, 1U);
  EXPECT_EQ(node.node->getStatus().m_incarnation_changes, 0U);
  advance(node);
  const auto peer{node.output->peer("node-a")};
  ASSERT_TRUE(peer.has_value());
  EXPECT_EQ(peer->incarnation(), 5U);
}

TEST(DmnDmesgNetMembershipTest, LegacyIncarnationZeroPeerIsTracked) {
  Node node;
  elect(node);
  const auto legacy{
      peerMessage(node, "node-a", dmn::DMesgStatePb::MasterPending)};
  deliver(node, legacy);
  deliver(node, legacy);

  EXPECT_EQ(node.node->getStatus().m_incarnation_changes, 0U);
  EXPECT_EQ(node.node->getStatus().m_replays_sent, 1U);
  EXPECT_NE(node.output->selfIncarnation(), 0U);
  advance(node);
  const auto peer{node.output->peer("node-a")};
  ASSERT_TRUE(peer.has_value());
  EXPECT_EQ(peer->incarnation(), 0U);

  deliver(node, peerMessage(node, "node-a", dmn::DMesgStatePb::Destroyed));
  deliver(node, legacy);
  EXPECT_EQ(node.node->getStatus().m_replays_sent, 1U);
  EXPECT_EQ(node.node->getStatus().m_incarnation_changes, 0U);
}

TEST(DmnDmesgNetMembershipTest, SuspectAndRemovalFollowDeliveredTicks) {
  Node node;
  elect(node);
  deliver(node,
          peerMessage(node, "node-a", dmn::DMesgStatePb::MasterPending, 3));
  advance(node, 9);
  EXPECT_EQ(node.node->getStatus().m_peers_suspected, 0U);
  EXPECT_TRUE(node.output->peer("node-a").has_value());

  advance(node);
  EXPECT_EQ(node.node->getStatus().m_peers_suspected, 1U);
  EXPECT_EQ(node.node->getStatus().m_peers_expired, 0U);
  EXPECT_TRUE(node.output->peer("node-a").has_value());

  advance(node, 4);
  EXPECT_EQ(node.node->getStatus().m_peers_expired, 0U);
  EXPECT_TRUE(node.output->peer("node-a").has_value());

  advance(node);
  EXPECT_EQ(node.node->getStatus().m_peers_expired, 1U);
  EXPECT_FALSE(node.output->peer("node-a").has_value());
}

TEST(DmnDmesgNetMembershipTest, ExpiryRecreatesLatestWithoutReplay) {
  Node node;
  elect(node);
  deliver(node,
          peerMessage(node, "node-a", dmn::DMesgStatePb::MasterPending, 7));
  deliver(node, peerMessage(node, "node-a", dmn::DMesgStatePb::Ready, 8));
  const auto changes{node.node->getStatus().m_incarnation_changes};
  const auto replays{node.node->getStatus().m_replays_sent};
  ASSERT_EQ(changes, 1U);
  ASSERT_EQ(replays, 2U);

  advance(node, 15);
  EXPECT_FALSE(node.output->peer("node-a").has_value());
  EXPECT_EQ(node.node->getStatus().m_peers_expired, 1U);

  deliver(node,
          peerMessage(node, "node-a", dmn::DMesgStatePb::MasterPending, 7));
  advance(node);
  EXPECT_FALSE(node.output->peer("node-a").has_value());
  EXPECT_EQ(node.node->getStatus().m_replays_sent, replays);
  EXPECT_EQ(node.node->getStatus().m_incarnation_changes, changes);

  deliver(node, peerMessage(node, "node-a", dmn::DMesgStatePb::Ready, 8));
  EXPECT_EQ(node.node->getStatus().m_replays_sent, replays);
  EXPECT_EQ(node.node->getStatus().m_incarnation_changes, changes);
  advance(node);
  const auto peer{node.output->peer("node-a")};
  ASSERT_TRUE(peer.has_value());
  EXPECT_EQ(peer->incarnation(), 8U);
}

TEST(DmnDmesgNetMembershipTest, DisabledLivenessKeepsSilentPeers) {
  const auto run{[](std::size_t expiry, std::size_t removal) {
    dmn::Dmn_DMesgNet::Options options;
    options.m_membership_expiry_ticks = expiry;
    options.m_membership_removal_ticks = removal;
    Node node{options};
    elect(node);
    deliver(node,
            peerMessage(node, "node-a", dmn::DMesgStatePb::MasterPending, 1));
    advance(node, 20);

    EXPECT_EQ(node.node->getStatus().m_peers_suspected, 0U);
    EXPECT_EQ(node.node->getStatus().m_peers_expired, 0U);
    EXPECT_TRUE(node.output->peer("node-a").has_value());
  }};

  run(0, 0);
  run(0, 15);
  run(10, 0);
}

TEST(DmnDmesgNetMembershipTest, InvalidMembershipOptionsClampToDefaults) {
  dmn::Dmn_DMesgNet::Options options;
  options.m_membership_expiry_ticks = 20;
  options.m_membership_removal_ticks = 5;
  Node node{options};
  elect(node);
  deliver(node,
          peerMessage(node, "node-a", dmn::DMesgStatePb::MasterPending, 6));

  advance(node, 5);
  EXPECT_EQ(node.node->getStatus().m_peers_suspected, 0U);
  EXPECT_EQ(node.node->getStatus().m_peers_expired, 0U);
  EXPECT_TRUE(node.output->peer("node-a").has_value());

  advance(node, 5);
  EXPECT_EQ(node.node->getStatus().m_peers_suspected, 1U);
  EXPECT_EQ(node.node->getStatus().m_peers_expired, 0U);
  EXPECT_TRUE(node.output->peer("node-a").has_value());

  advance(node, 5);
  EXPECT_EQ(node.node->getStatus().m_peers_expired, 1U);
  EXPECT_FALSE(node.output->peer("node-a").has_value());
}

} // namespace
