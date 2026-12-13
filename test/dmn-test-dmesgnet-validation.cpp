/**
 * Copyright © 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-test-dmesgnet-validation.cpp
 * @brief Exercise DMesgNet inbound rejection and output-failure contracts.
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
#include <stdexcept>
#include <string>
#include <system_error>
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
    m_changed.wait(lock, [this] {
      return m_stopped || !m_input.empty() || m_throw_oversized;
    });
    if (m_stopped && m_input.empty() && !m_throw_oversized) {
      return std::nullopt;
    }

    if (m_throw_oversized) {
      m_throw_oversized = false;
      ++m_completed;
      m_changed.notify_all();

      throw std::system_error(std::make_error_code(std::errc::message_size),
                              "injected oversized datagram");
    }

    auto value{std::move(m_input.front())};
    m_input.pop_front();
    ++m_delivered;
    ++m_completed;
    m_changed.notify_all();

    return value;
  }

  void write(const std::string &value) override {
    std::lock_guard lock{m_mutex};
    dmn::DMesgPb message;
    if (m_fail_writes || (m_fail_playback && message.ParseFromString(value) &&
                          message.playback())) {
      throw std::runtime_error("injected output failure");
    }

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

  void throwOversizedRead() {
    std::lock_guard lock{m_mutex};
    m_throw_oversized = true;
    m_changed.notify_all();
  }

  void failWrites() {
    std::lock_guard lock{m_mutex};
    m_fail_writes = true;
  }

  void failPlaybackWrites() {
    std::lock_guard lock{m_mutex};
    m_fail_playback = true;
  }

  auto playbackCount() -> std::size_t {
    std::lock_guard lock{m_mutex};
    std::size_t count{};
    for (const auto &payload : m_output) {
      dmn::DMesgPb message;
      if (message.ParseFromString(payload) && message.playback()) {
        ++count;
      }
    }

    return count;
  }

  auto waitUntilProcessed(std::uint64_t completed) -> bool {
    std::unique_lock lock{m_mutex};

    return m_changed.wait_for(lock, std::chrono::seconds{3}, [&] {
      return m_completed >= completed && m_read_entries > m_completed;
    });
  }

private:
  std::mutex m_mutex;
  std::condition_variable m_changed;
  std::deque<std::string> m_input;
  std::vector<std::string> m_output;
  std::uint64_t m_read_entries{};
  std::uint64_t m_delivered{};
  std::uint64_t m_completed{};
  bool m_stopped{};
  bool m_throw_oversized{};
  bool m_fail_writes{};
  bool m_fail_playback{};
};

class ManualHeartbeat final : public dmn::Dmn_DMesgNet::Heartbeat {
public:
  explicit ManualHeartbeat(std::function<void()> tick)
      : m_tick{std::move(tick)} {}

  void tick() { m_tick(); }

private:
  std::function<void()> m_tick;
};

template <typename Predicate> auto waitUntil(Predicate predicate) -> bool {
  const auto deadline{std::chrono::steady_clock::now() +
                      std::chrono::seconds{3}};
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }

    std::this_thread::yield();
  }

  return predicate();
}

auto serialize(const dmn::DMesgPb &message) -> std::string {
  std::string payload;
  EXPECT_TRUE(message.SerializeToString(&payload));

  return payload;
}

auto applicationMessage(const std::string &topic) -> dmn::DMesgPb {
  dmn::DMesgPb message;
  message.set_type(dmn::DMesgTypePb::message);
  message.set_topic(topic);
  message.set_sourceidentifier("sender");

  return message;
}

auto sysMessage(const std::string &identifier, dmn::DMesgStatePb state,
                const std::string &master) -> dmn::DMesgPb {
  dmn::DMesgPb message;
  message.set_type(dmn::DMesgTypePb::sys);
  message.set_topic(dmn::kDMesgSysIdentifier);
  auto *self{message.mutable_body()->mutable_sys()->mutable_self()};
  self->set_identifier(identifier);
  self->set_state(state);
  self->set_masteridentifier(master);
  self->mutable_initializedtimestamp()->set_seconds(1);
  self->mutable_updatedtimestamp()->set_seconds(1);

  return message;
}

auto readyMessage() -> dmn::DMesgPb {
  return sysMessage("peer", dmn::DMesgStatePb::Ready, "peer");
}

void sync(dmn::Dmn_DMesgNet &node) {
  node.addExecTaskWithWait([] {})->wait();
}

TEST(DmnDmesgNetValidationTest, CountsRejectedEnvelopesAndSelfImpersonation) {
  auto input{std::make_shared<TestIo>()};
  auto output{std::make_shared<TestIo>()};
  dmn::Dmn_DMesgNet::Options options;
  options.m_max_frame_bytes = 128;
  options.m_heartbeat_factory = [](std::function<void()> tick) {
    return std::make_unique<ManualHeartbeat>(std::move(tick));
  };
  dmn::Dmn_DMesgNet node{"validation-node", input, output, options};

  dmn::DMesgPb invalidType;
  invalidType.set_type(dmn::DMesgTypePb::INVALID);
  invalidType.set_topic("invalid-type");
  input->deliver(serialize(invalidType));
  input->deliver(serialize(applicationMessage(dmn::kDMesgSysIdentifier)));
  auto sysBody{applicationMessage("app")};
  sysBody.mutable_body()->mutable_sys()->mutable_self()->set_identifier(
      "embedded");
  input->deliver(serialize(sysBody));
  auto wrongTopic{readyMessage()};
  wrongTopic.set_topic("not-sys");
  input->deliver(serialize(wrongTopic));
  dmn::DMesgPb missingSelf;
  missingSelf.set_type(dmn::DMesgTypePb::sys);
  missingSelf.set_topic(dmn::kDMesgSysIdentifier);
  input->deliver(serialize(missingSelf));
  input->deliver(serialize(sysMessage("", dmn::DMesgStatePb::Ready, "")));
  input->deliver(
      serialize(sysMessage("bad-state", dmn::DMesgStatePb::Invalid, "")));
  auto undefinedState{readyMessage()};
  undefinedState.mutable_body()->mutable_sys()->mutable_self()->set_state(
      static_cast<dmn::DMesgStatePb>(99));
  input->deliver(serialize(undefinedState));
  auto missingTimestamp{readyMessage()};
  missingTimestamp.mutable_body()
      ->mutable_sys()
      ->mutable_self()
      ->clear_initializedtimestamp();
  input->deliver(serialize(missingTimestamp));
  auto invalidTimestamp{readyMessage()};
  invalidTimestamp.mutable_body()
      ->mutable_sys()
      ->mutable_self()
      ->mutable_updatedtimestamp()
      ->set_nanos(-1);
  input->deliver(serialize(invalidTimestamp));
  input->deliver(
      serialize(sysMessage("inconsistent", dmn::DMesgStatePb::Ready, "")));
  input->deliver(serialize(
      sysMessage("pending", dmn::DMesgStatePb::MasterPending, "claimed")));
  input->deliver(serialize(sysMessage(
      "validation-node", dmn::DMesgStatePb::Ready, "validation-node")));
  input->deliver(serialize(sysMessage(
      "validation-node", dmn::DMesgStatePb::Ready, "validation-node")));
  input->deliver("");
  input->deliver(std::string{"\x80", 1});
  input->deliver(std::string(129, 'x'));
  input->throwOversizedRead();
  ASSERT_TRUE(input->waitUntilProcessed(18));
  const auto rejected{node.getStatus()};
  EXPECT_EQ(rejected.m_invalid_input, 14U);
  EXPECT_EQ(rejected.m_malformed_input, 2U);
  EXPECT_EQ(rejected.m_oversized_input, 2U);
  EXPECT_EQ(rejected.m_invalid_envelopes, 18U);
  EXPECT_FALSE(rejected.m_ready);

  input->deliver(serialize(readyMessage()));
  ASSERT_TRUE(waitUntil([&] { return node.getStatus().m_ready; }));
  EXPECT_EQ(node.getStatus().m_invalid_envelopes, 18U);
}

TEST(DmnDmesgNetValidationTest, OwnSysEchoIsNotSelfImpersonation) {
  auto input{std::make_shared<TestIo>()};
  auto output{std::make_shared<TestIo>()};
  dmn::Dmn_DMesgNet::Options options;
  options.m_heartbeat_factory = [](std::function<void()> tick) {
    return std::make_unique<ManualHeartbeat>(std::move(tick));
  };
  dmn::Dmn_DMesgNet node{"echo-node", input, output, options};

  auto echo{sysMessage("echo-node", dmn::DMesgStatePb::Ready, "echo-node")};
  echo.set_sourcewritehandleridentifier("echo-node");
  input->deliver(serialize(echo));
  ASSERT_TRUE(input->waitUntilProcessed(1));
  sync(node);

  const auto afterEcho{node.getStatus()};
  EXPECT_EQ(afterEcho.m_invalid_input, 0U);
  EXPECT_EQ(afterEcho.m_invalid_envelopes, 0U);
  EXPECT_FALSE(afterEcho.m_ready);

  input->deliver(serialize(
      sysMessage("echo-node", dmn::DMesgStatePb::Ready, "echo-node")));
  ASSERT_TRUE(input->waitUntilProcessed(2));
  sync(node);

  const auto impersonated{node.getStatus()};
  EXPECT_EQ(impersonated.m_invalid_input, 1U);
  EXPECT_EQ(impersonated.m_invalid_envelopes, 1U);
  EXPECT_FALSE(impersonated.m_ready);
}

TEST(DmnDmesgNetValidationTest, FailingOutputDoesNotRecordSentState) {
  auto output{std::make_shared<TestIo>()};
  output->failWrites();
  dmn::Dmn_DMesgNet node{"direct-send", nullptr, output};
  auto writer{node.openHandler("writer")};
  writer->write(applicationMessage("unsent"));

  ASSERT_TRUE(
      waitUntil([&] { return node.getStatus().m_output_failures == 1; }));
  EXPECT_FALSE(node.getTopicLastMessage("unsent").has_value());

  auto replacement{std::make_shared<TestIo>()};
  ASSERT_TRUE(node.setOutputHandler(replacement));
  writer->write(applicationMessage("sent"));
  ASSERT_TRUE(
      waitUntil([&] { return node.getTopicLastMessage("sent").has_value(); }));
  EXPECT_EQ(node.getStatus().m_output_failures, 1U);
}

TEST(DmnDmesgNetValidationTest, AbsentOutputIsNotAFailure) {
  dmn::Dmn_DMesgNet node{"absent-output"};
  auto writer{node.openHandler("writer")};
  writer->write(applicationMessage("local-only"));
  sync(node);

  const auto status{node.getStatus()};
  EXPECT_EQ(status.m_output_failures, 0U);
  EXPECT_EQ(status.m_output_dropped, 0U);
}

TEST(DmnDmesgNetValidationTest, FailingHeartbeatStillAdvancesElection) {
  auto input{std::make_shared<TestIo>()};
  auto output{std::make_shared<TestIo>()};
  output->failWrites();
  ManualHeartbeat *clock{};
  dmn::Dmn_DMesgNet::Options options;
  options.m_heartbeat_factory = [&clock](std::function<void()> tick) {
    auto timer{std::make_unique<ManualHeartbeat>(std::move(tick))};
    clock = timer.get();
    return timer;
  };
  dmn::Dmn_DMesgNet node{"heartbeat-failure", input, output, options};
  ASSERT_NE(clock, nullptr);

  for (int i{0}; i < DMN_DMESGNET_MASTERPENDING_MAX_COUNTER; ++i) {
    clock->tick();
    sync(node);
  }

  EXPECT_TRUE(node.getStatus().m_ready);
  EXPECT_EQ(node.getStatus().m_output_failures, 1U);
}

TEST(DmnDmesgNetValidationTest, ReplayFailureDoesNotSkipHeartbeatBookkeeping) {
  auto input{std::make_shared<TestIo>()};
  auto output{std::make_shared<TestIo>()};
  ManualHeartbeat *clock{};
  dmn::Dmn_DMesgNet::Options options;
  options.m_heartbeat_factory = [&clock](std::function<void()> tick) {
    auto timer{std::make_unique<ManualHeartbeat>(std::move(tick))};
    clock = timer.get();
    return timer;
  };
  dmn::Dmn_DMesgNet node{"replay-failure", input, output, options};
  ASSERT_NE(clock, nullptr);
  for (int i{0}; i < DMN_DMESGNET_MASTERPENDING_MAX_COUNTER; ++i) {
    clock->tick();
    sync(node);
  }
  ASSERT_TRUE(node.getStatus().m_ready);

  auto writer{node.openHandler("writer")};
  writer->write(applicationMessage("cached"));
  ASSERT_TRUE(waitUntil(
      [&] { return node.getTopicLastMessage("cached").has_value(); }));

  auto failing{std::make_shared<TestIo>()};
  failing->failPlaybackWrites();
  ASSERT_TRUE(node.setOutputHandler(failing));
  input->deliver(
      serialize(sysMessage("peer", dmn::DMesgStatePb::MasterPending, "")));
  ASSERT_TRUE(input->waitUntilProcessed(1));
  sync(node);

  clock->tick();
  sync(node);
  EXPECT_GE(node.getStatus().m_output_failures, 1U);

  auto recovered{std::make_shared<TestIo>()};
  ASSERT_TRUE(node.setOutputHandler(recovered));
  clock->tick();
  sync(node);
  EXPECT_EQ(recovered->playbackCount(), 0U);
}

TEST(DmnDmesgNetValidationTest, ConflictRepairIsCountedWhenUnavailable) {
  auto input{std::make_shared<TestIo>()};
  dmn::Dmn_DMesgNet node{"repair", input};
  auto missing{applicationMessage("missing")};
  missing.set_conflict(true);
  input->deliver(serialize(missing));
  ASSERT_TRUE(waitUntil([&] { return node.getStatus().m_repair_unavailable; }));

  input->deliver(serialize(applicationMessage("cached")));
  ASSERT_TRUE(waitUntil(
      [&] { return node.getTopicLastMessage("cached").has_value(); }));
  auto conflict{applicationMessage("cached")};
  conflict.set_conflict(true);
  input->deliver(serialize(conflict));
  ASSERT_TRUE(
      waitUntil([&] { return node.getStatus().m_repair_unavailable == 2; }));
  EXPECT_EQ(node.getStatus().m_output_failures, 0U);
}

} // namespace
