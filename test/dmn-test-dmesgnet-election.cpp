/**
 * Copyright © 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-test-dmesgnet-election.cpp
 * @brief Exercise deterministic DMesgNet election seniority and tick timeouts.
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
#include <thread>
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

  auto latestMaster() -> std::string {
    std::unique_lock lock{m_mutex};
    m_changed.wait_for(lock, std::chrono::seconds{3},
                       [&] { return !latestMasterLocked().empty(); });

    return latestMasterLocked();
  }

  auto initializedTimestamp() -> google::protobuf::Timestamp {
    std::unique_lock lock{m_mutex};
    m_changed.wait_for(lock, std::chrono::seconds{3},
                       [&] { return latestSelfLocked() != nullptr; });
    const auto *self{latestSelfLocked()};
    EXPECT_NE(self, nullptr);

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

  auto latestMasterLocked() const -> std::string {
    const auto *self{latestSelfLocked()};

    return self == nullptr ? std::string{} : self->masteridentifier();
  }

  mutable dmn::DMesgPb m_latest;
  std::mutex m_mutex;
  std::condition_variable m_changed;
  std::deque<std::string> m_input;
  std::vector<std::string> m_output;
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

auto serialize(const dmn::DMesgPb &message) -> std::string {
  std::string payload;
  EXPECT_TRUE(message.SerializeToString(&payload));

  return payload;
}

auto claim(const std::string &identifier, const std::string &master,
           const google::protobuf::Timestamp &timestamp) -> dmn::DMesgPb {
  dmn::DMesgPb message;
  message.set_type(dmn::DMesgTypePb::sys);
  message.set_topic(dmn::kDMesgSysIdentifier);
  auto *self{message.mutable_body()->mutable_sys()->mutable_self()};
  self->set_identifier(identifier);
  self->set_state(dmn::DMesgStatePb::Ready);
  self->set_masteridentifier(master);
  *self->mutable_initializedtimestamp() = timestamp;
  *self->mutable_updatedtimestamp() = timestamp;

  return message;
}

void sync(dmn::Dmn_DMesgNet &node) {
  node.addExecTaskWithWait([] {})->wait();
}

auto waitForMaster(dmn::Dmn_DMesgNet &node, TestIo &output,
                   const std::string &expected) -> bool {
  const auto deadline{std::chrono::steady_clock::now() +
                      std::chrono::seconds{3}};
  while (std::chrono::steady_clock::now() < deadline) {
    sync(node);
    if (output.latestMaster() == expected) {
      return true;
    }

    std::this_thread::yield();
  }

  return output.latestMaster() == expected;
}

auto electSelf(dmn::Dmn_DMesgNet &node, ManualHeartbeat &clock) -> void {
  for (int i{0}; i < DMN_DMESGNET_MASTERPENDING_MAX_COUNTER; ++i) {
    clock.tick();
    sync(node);
  }
}

TEST(DmnDmesgNetElectionTest, EqualTimestampUsesSmallerIdentifier) {
  auto input{std::make_shared<TestIo>()};
  auto output{std::make_shared<TestIo>()};
  ManualHeartbeat *clock{};
  dmn::Dmn_DMesgNet::Options options;
  options.m_heartbeat_factory = [&clock](std::function<void()> tick) {
    auto timer{std::make_unique<ManualHeartbeat>(std::move(tick))};
    clock = timer.get();
    return timer;
  };
  dmn::Dmn_DMesgNet node{"node-m", input, output, options};
  ASSERT_NE(clock, nullptr);
  electSelf(node, *clock);
  ASSERT_TRUE(node.getStatus().m_ready);
  const auto timestamp{output->initializedTimestamp()};

  input->deliver(serialize(claim("node-z", "node-z", timestamp)));
  ASSERT_TRUE(input->waitUntilProcessed(1));
  EXPECT_TRUE(waitForMaster(node, *output, "node-m"));

  input->deliver(serialize(claim("node-a", "node-a", timestamp)));
  ASSERT_TRUE(input->waitUntilProcessed(2));
  EXPECT_TRUE(waitForMaster(node, *output, "node-a"));
}

TEST(DmnDmesgNetElectionTest, EqualTimestampClaimsConvergeInBothOrders) {
  const auto run{[](const std::vector<std::string> &order) {
    auto input{std::make_shared<TestIo>()};
    auto output{std::make_shared<TestIo>()};
    ManualHeartbeat *clock{};
    dmn::Dmn_DMesgNet::Options options;
    options.m_heartbeat_factory = [&clock](std::function<void()> tick) {
      auto timer{std::make_unique<ManualHeartbeat>(std::move(tick))};
      clock = timer.get();
      return timer;
    };
    dmn::Dmn_DMesgNet node{"node-m", input, output, options};
    ASSERT_NE(clock, nullptr);
    electSelf(node, *clock);
    const auto timestamp{output->initializedTimestamp()};
    std::uint64_t completed{};
    for (const auto &identifier : order) {
      input->deliver(serialize(claim(identifier, identifier, timestamp)));
      ++completed;
      ASSERT_TRUE(input->waitUntilProcessed(completed));
      sync(node);
    }
    EXPECT_TRUE(waitForMaster(node, *output, "node-a"));
  }};

  run({"node-z", "node-a"});
  run({"node-a", "node-z"});
}

TEST(DmnDmesgNetElectionTest, EarlierTimestampOutranksSmallerIdentifier) {
  auto input{std::make_shared<TestIo>()};
  auto output{std::make_shared<TestIo>()};
  ManualHeartbeat *clock{};
  dmn::Dmn_DMesgNet::Options options;
  options.m_heartbeat_factory = [&clock](std::function<void()> tick) {
    auto timer{std::make_unique<ManualHeartbeat>(std::move(tick))};
    clock = timer.get();
    return timer;
  };
  dmn::Dmn_DMesgNet node{"node-a", input, output, options};
  ASSERT_NE(clock, nullptr);
  electSelf(node, *clock);
  auto timestamp{output->initializedTimestamp()};
  timestamp.set_seconds(timestamp.seconds() - 1);
  input->deliver(serialize(claim("node-z", "node-z", timestamp)));
  ASSERT_TRUE(input->waitUntilProcessed(1));

  EXPECT_TRUE(waitForMaster(node, *output, "node-z"));
}

TEST(DmnDmesgNetElectionTest, PendingAndSyncTimeoutsRemainTickCounts) {
  auto input{std::make_shared<TestIo>()};
  auto output{std::make_shared<TestIo>()};
  ManualHeartbeat *clock{};
  dmn::Dmn_DMesgNet::Options options;
  options.m_heartbeat_factory = [&clock](std::function<void()> tick) {
    auto timer{std::make_unique<ManualHeartbeat>(std::move(tick))};
    clock = timer.get();
    return timer;
  };
  dmn::Dmn_DMesgNet node{"node-m", input, output, options};
  ASSERT_NE(clock, nullptr);
  EXPECT_FALSE(node.getStatus().m_ready);
  electSelf(node, *clock);
  EXPECT_TRUE(node.getStatus().m_ready);

  const auto timestamp{output->initializedTimestamp()};
  auto earlier{timestamp};
  earlier.set_seconds(timestamp.seconds() - 1);
  input->deliver(serialize(claim("node-a", "node-a", earlier)));
  ASSERT_TRUE(input->waitUntilProcessed(1));
  ASSERT_TRUE(waitForMaster(node, *output, "node-a"));

  for (int i{0}; i < DMN_DMESGNET_MASTERSYNC_MAX_COUNTER - 1; ++i) {
    clock->tick();
    sync(node);
  }
  EXPECT_TRUE(node.getStatus().m_ready);
  clock->tick();
  sync(node);
  EXPECT_FALSE(node.getStatus().m_ready);
}

} // namespace
