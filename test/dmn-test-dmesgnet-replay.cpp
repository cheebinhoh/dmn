/**
 * Copyright © 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-test-dmesgnet-replay.cpp
 * @brief Exercise join-triggered DMesgNet topic replay.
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
#include <vector>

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

  auto messages() -> std::vector<dmn::DMesgPb> {
    std::lock_guard lock{m_mutex};
    std::vector<dmn::DMesgPb> result;
    for (const auto &payload : m_output) {
      dmn::DMesgPb message;
      if (message.ParseFromString(payload)) {
        result.push_back(std::move(message));
      }
    }

    return result;
  }

  auto selfTimestamp() -> google::protobuf::Timestamp {
    std::unique_lock lock{m_mutex};
    m_changed.wait_for(lock, std::chrono::seconds{3},
                       [&] { return latestSelfLocked() != nullptr; });
    const auto *self{latestSelfLocked()};

    return self == nullptr ? google::protobuf::Timestamp{}
                           : self->initializedtimestamp();
  }

private:
  auto latestSelfLocked() const -> const dmn::DMesgSysNodePb * {
    for (auto iterator{m_output.rbegin()}; iterator != m_output.rend();
         ++iterator) {
      dmn::DMesgPb message;
      if (message.ParseFromString(*iterator) &&
          message.type() == dmn::DMesgTypePb::sys && message.has_body() &&
          message.body().has_sys() && message.body().sys().has_self()) {
        m_latest = message;

        return &m_latest.body().sys().self();
      }
    }

    return nullptr;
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
  int writers{};

  explicit Node(std::string name = "node-m",
                dmn::Dmn_DMesgNet::Options options = {}) {
    options.m_heartbeat_factory = [this](std::function<void()> tick) {
      auto timer{std::make_unique<ManualHeartbeat>(std::move(tick))};
      clock = timer.get();

      return timer;
    };
    node = std::make_unique<dmn::Dmn_DMesgNet>(name, input, output,
                                               std::move(options));
    const auto deadline{std::chrono::steady_clock::now() +
                        std::chrono::seconds{3}};
    while (output->writeCount() == 0 &&
           std::chrono::steady_clock::now() < deadline) {
      node->addExecTaskWithWait([] {})->wait();
    }
  }
};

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

auto serialize(const dmn::DMesgPb &message) -> std::string {
  std::string payload;
  EXPECT_TRUE(message.SerializeToString(&payload));

  return payload;
}

auto peerMessage(Node &node, const std::string &identifier,
                 dmn::DMesgStatePb state,
                 std::uint64_t incarnation) -> dmn::DMesgPb {
  auto timestamp{node.output->selfTimestamp()};
  timestamp.set_seconds(timestamp.seconds() + 1);
  dmn::DMesgPb message;
  message.set_type(dmn::DMesgTypePb::sys);
  message.set_topic(dmn::kDMesgSysIdentifier);
  auto *self{message.mutable_body()->mutable_sys()->mutable_self()};
  self->set_identifier(identifier);
  self->set_state(state);
  self->set_incarnation(incarnation);
  if (state == dmn::DMesgStatePb::Ready) {
    self->set_masteridentifier(identifier);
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

auto playbackMessages(Node &node) -> std::vector<dmn::DMesgPb> {
  std::vector<dmn::DMesgPb> result;
  for (const auto &message : node.output->messages()) {
    if (message.type() == dmn::DMesgTypePb::message && message.force() &&
        message.playback()) {
      result.push_back(message);
    }
  }

  return result;
}

void publish(Node &node, const std::string &topic, const std::string &body,
             bool waitForOutput) {
  auto writer{node.node->openHandler("writer-" + std::to_string(++node.writers),
                                     topic)};
  dmn::DMesgPb message;
  message.set_type(dmn::DMesgTypePb::message);
  message.set_topic(topic);
  message.mutable_body()->set_message(body);
  writer->write(message);
  if (!waitForOutput) {
    return;
  }

  const auto deadline{std::chrono::steady_clock::now() +
                      std::chrono::seconds{3}};
  while (std::chrono::steady_clock::now() < deadline) {
    sync(*node.node);
    for (const auto &written : node.output->messages()) {
      if (written.topic() == topic &&
          written.type() == dmn::DMesgTypePb::message) {
        return;
      }
    }
  }

  FAIL() << "published message was not written";
}

TEST(DmnDmesgNetReplayTest, JoinReplaysCachedTopicWithForcePlayback) {
  Node node;
  elect(node);
  publish(node, "orders", "cached", true);
  const auto before{playbackMessages(node).size()};

  deliver(node,
          peerMessage(node, "node-a", dmn::DMesgStatePb::MasterPending, 4));

  EXPECT_EQ(node.node->getStatus().m_replays_sent, 1U);
  const auto replayed{playbackMessages(node)};
  ASSERT_EQ(replayed.size(), before + 1);
  EXPECT_EQ(replayed.back().topic(), "orders");
  EXPECT_EQ(replayed.back().body().message(), "cached");
  EXPECT_TRUE(replayed.back().force());
  EXPECT_TRUE(replayed.back().playback());
}

TEST(DmnDmesgNetReplayTest, RejoinReplaysAndDuplicateDoesNot) {
  Node node;
  elect(node);
  publish(node, "orders", "cached", true);
  deliver(node,
          peerMessage(node, "node-a", dmn::DMesgStatePb::MasterPending, 4));
  const auto afterJoin{playbackMessages(node).size()};
  const auto replays{node.node->getStatus().m_replays_sent};

  deliver(node,
          peerMessage(node, "node-a", dmn::DMesgStatePb::MasterPending, 4));
  EXPECT_EQ(node.node->getStatus().m_replays_sent, replays);
  EXPECT_EQ(playbackMessages(node).size(), afterJoin);

  deliver(node, peerMessage(node, "node-a", dmn::DMesgStatePb::Ready, 9));
  EXPECT_EQ(node.node->getStatus().m_replays_sent, replays + 1);
  ASSERT_EQ(playbackMessages(node).size(), afterJoin + 1);
  EXPECT_TRUE(playbackMessages(node).back().force());
  EXPECT_TRUE(playbackMessages(node).back().playback());
}

TEST(DmnDmesgNetReplayTest, ReplacementAtEqualCountStillReplays) {
  Node node;
  elect(node);
  publish(node, "orders", "cached", true);
  deliver(node,
          peerMessage(node, "node-a", dmn::DMesgStatePb::MasterPending, 1));
  deliver(node,
          peerMessage(node, "node-b", dmn::DMesgStatePb::MasterPending, 2));
  advance(node);
  const auto before{playbackMessages(node).size()};
  const auto replays{node.node->getStatus().m_replays_sent};

  deliver(node, peerMessage(node, "node-a", dmn::DMesgStatePb::Destroyed, 1));
  deliver(node,
          peerMessage(node, "node-c", dmn::DMesgStatePb::MasterPending, 3));

  EXPECT_EQ(node.node->getStatus().m_replays_sent, replays + 1);
  EXPECT_EQ(playbackMessages(node).size(), before + 1);
}

TEST(DmnDmesgNetReplayTest, EstablishedPeerHasNoReplaySideEffects) {
  Node master;
  elect(master);
  publish(master, "orders", "established", true);
  auto original{std::optional<dmn::DMesgPb>{}};
  for (const auto &message : master.output->messages()) {
    if (message.topic() == "orders" && !message.playback()) {
      original = message;
    }
  }
  ASSERT_TRUE(original.has_value());

  Node peer{"node-c"};
  std::mutex receivedMutex;
  std::condition_variable receivedChanged;
  std::vector<dmn::DMesgPb> received;
  auto observer{peer.node->openHandler(
      "observer", "orders", [](const dmn::DMesgPb &) { return true; },
      [&](dmn::DMesgPb message) {
        std::lock_guard lock{receivedMutex};
        received.push_back(std::move(message));
        receivedChanged.notify_all();
      })};
  peer.input->deliver(serialize(*original));
  ASSERT_TRUE(peer.input->waitUntilProcessed(1));
  {
    std::unique_lock lock{receivedMutex};
    ASSERT_TRUE(receivedChanged.wait_for(lock, std::chrono::seconds{3},
                                         [&] { return !received.empty(); }));
  }
  EXPECT_FALSE(received.front().conflict());
  EXPECT_FALSE(observer->isInConflict("orders"));

  deliver(master,
          peerMessage(master, "node-a", dmn::DMesgStatePb::MasterPending, 8));
  auto replay{std::optional<dmn::DMesgPb>{}};
  for (const auto &message : playbackMessages(master)) {
    if (message.topic() == "orders") {
      replay = message;
    }
  }
  ASSERT_TRUE(replay.has_value());
  peer.input->deliver(serialize(*replay));
  ASSERT_TRUE(peer.input->waitUntilProcessed(2));
  sync(*peer.node);

  // Established handlers do not receive later playback deliveries. The replay
  // must still be accepted without conflict or repair.
  EXPECT_EQ(received.size(), 1U);
  EXPECT_FALSE(received.front().conflict());
  EXPECT_FALSE(observer->isInConflict("orders"));
  EXPECT_EQ(peer.node->getStatus().m_repair_unavailable, 0U);
  EXPECT_EQ(peer.node->getStatus().m_replays_sent, 0U);
}

TEST(DmnDmesgNetReplayTest, FollowerDefersJoinsToOneMasterPass) {
  Node node;
  publish(node, "orders", "pending", false);
  sync(*node.node);
  deliver(node,
          peerMessage(node, "node-a", dmn::DMesgStatePb::MasterPending, 1));
  deliver(node,
          peerMessage(node, "node-b", dmn::DMesgStatePb::MasterPending, 2));
  EXPECT_EQ(node.node->getStatus().m_replays_sent, 0U);
  EXPECT_TRUE(playbackMessages(node).empty());

  elect(node);
  sync(*node.node);
  EXPECT_EQ(node.node->getStatus().m_replays_sent, 1U);
  const auto replayed{playbackMessages(node)};
  ASSERT_EQ(replayed.size(), 1U);
  EXPECT_EQ(replayed.front().topic(), "orders");
  EXPECT_EQ(replayed.front().body().message(), "pending");
}

TEST(DmnDmesgNetReplayTest, EmptyCacheAndAbsentOutputAreNoOps) {
  Node empty;
  elect(empty);
  deliver(empty,
          peerMessage(empty, "node-a", dmn::DMesgStatePb::MasterPending, 1));
  EXPECT_EQ(empty.node->getStatus().m_replays_sent, 1U);
  EXPECT_TRUE(playbackMessages(empty).empty());
  EXPECT_EQ(empty.node->getStatus().m_output_failures, 0U);

  Node silent;
  elect(silent);
  publish(silent, "orders", "cached", true);
  ASSERT_TRUE(silent.node->setOutputHandler(nullptr));
  const auto failures{silent.node->getStatus().m_output_failures};
  deliver(silent,
          peerMessage(silent, "node-a", dmn::DMesgStatePb::MasterPending, 2));

  EXPECT_EQ(silent.node->getStatus().m_replays_sent, 1U);
  EXPECT_EQ(silent.node->getStatus().m_output_failures, failures);
  EXPECT_EQ(silent.node->getStatus().m_incarnation_changes, 0U);
}

} // namespace
