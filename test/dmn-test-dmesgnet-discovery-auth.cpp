/**
 * Copyright © 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-test-dmesgnet-discovery-auth.cpp
 * @brief Fake-seam tests for authenticated discovery admission.
 */

#include "dmn-dmesgnet-discovery.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <vector>

namespace {

using Coordinator = dmn::Dmn_DMesgNetDiscovery;

struct FakeIo final : dmn::Dmn_DiscoveryHandshakeIo {
  auto readFrame(std::chrono::steady_clock::time_point)
      -> std::expected<std::vector<std::uint8_t>, std::string> override {
    return std::vector<std::uint8_t>{};
  }

  auto writeFrame(std::span<const std::uint8_t>)
      -> std::expected<void, std::string> override {
    return {};
  }
};

struct ScriptedAuth final : dmn::Dmn_DiscoveryAuthenticator {
  explicit ScriptedAuth(dmn::Dmn_DiscoveryAuthResult result)
      : m_result{std::move(result)} {}

  auto authenticate(dmn::Dmn_DiscoveryHandshakeIo &,
                    const dmn::Dmn_DiscoveryHandshakeRequest &)
      -> dmn::Dmn_DiscoveryAuthResult override {
    return m_result;
  }

  dmn::Dmn_DiscoveryAuthResult m_result;
};

struct CountingSession final : Coordinator::Session {
  explicit CountingSession(int &constructed) : m_constructed{constructed} {
    ++m_constructed;
  }

  void shutdown() noexcept override {}

  int &m_constructed;
};

struct ReadySession final : Coordinator::Session {
  explicit ReadySession(std::atomic<bool> &ready, int &closed)
      : m_ready{ready}, m_closed{closed} {}

  void shutdown() noexcept override { ++m_closed; }

  auto ready() const noexcept -> bool override { return m_ready.load(); }

  std::atomic<bool> &m_ready;
  int &m_closed;
};

auto request() -> dmn::Dmn_DiscoveryHandshakeRequest {
  dmn::Dmn_DiscoveryHandshakeRequest value;
  value.m_local_identity = "local";
  value.m_expected_peer_identity = "peer";
  value.m_key_id = {'k', 'e', 'y'};

  return value;
}

auto containsSecret(const std::string &detail) -> bool {
  return detail.find("secret-psk") != std::string::npos ||
         detail.find("nonce") != std::string::npos ||
         detail.find("mac-bytes") != std::string::npos;
}

TEST(DmnDiscoveryAuthSeam, SuccessConstructsOneSession) {
  FakeIo io;
  ScriptedAuth auth{dmn::Dmn_DiscoveryAuthResult{
      true, false, dmn::Dmn_DiscoveryAuthReason::None, "secret-psk", "peer"}};
  int constructed{};
  const auto admitted{Coordinator::admitAuthenticated(auth, io, request(), [&] {
    return std::make_unique<CountingSession>(constructed);
  })};

  ASSERT_TRUE(admitted.has_value());
  EXPECT_NE(admitted->get(), nullptr);
  EXPECT_EQ(constructed, 1);
}

TEST(DmnDiscoveryAuthSeam, PermanentFailureConstructsNoSession) {
  FakeIo io;
  dmn::Dmn_DiscoveryAuthResult failure;
  failure.m_detail = "secret-psk nonce mac-bytes";
  failure.m_reason = dmn::Dmn_DiscoveryAuthReason::Authentication;
  ScriptedAuth auth{failure};
  int constructed{};
  const auto admitted{Coordinator::admitAuthenticated(auth, io, request(), [&] {
    return std::make_unique<CountingSession>(constructed);
  })};

  ASSERT_FALSE(admitted.has_value());
  EXPECT_EQ(constructed, 0);
  EXPECT_FALSE(admitted.error().transient);
  EXPECT_EQ(admitted.error().reason,
            Coordinator::FactoryError::Reason::Authentication);
  EXPECT_FALSE(containsSecret(admitted.error().detail));
}

TEST(DmnDiscoveryAuthSeam, TransientFailureStaysRetryableAndSecretFree) {
  FakeIo io;
  dmn::Dmn_DiscoveryAuthResult failure;
  failure.m_transient = true;
  failure.m_reason = dmn::Dmn_DiscoveryAuthReason::Transport;
  failure.m_detail = "secret-psk";
  ScriptedAuth auth{failure};
  int constructed{};
  const auto admitted{Coordinator::admitAuthenticated(auth, io, request(), [&] {
    return std::make_unique<CountingSession>(constructed);
  })};

  ASSERT_FALSE(admitted.has_value());
  EXPECT_EQ(constructed, 0);
  EXPECT_TRUE(admitted.error().transient);
  EXPECT_EQ(admitted.error().reason,
            Coordinator::FactoryError::Reason::Transport);
  EXPECT_FALSE(containsSecret(admitted.error().detail));
}

TEST(DmnDiscoveryAuthSeam, IdentityMismatchIsPermanentAndConstructsNothing) {
  FakeIo io;
  ScriptedAuth auth{dmn::Dmn_DiscoveryAuthResult{
      true, false, dmn::Dmn_DiscoveryAuthReason::None, {}, "other"}};
  int constructed{};
  const auto admitted{Coordinator::admitAuthenticated(auth, io, request(), [&] {
    return std::make_unique<CountingSession>(constructed);
  })};

  ASSERT_FALSE(admitted.has_value());
  EXPECT_EQ(constructed, 0);
  EXPECT_FALSE(admitted.error().transient);
  EXPECT_EQ(admitted.error().reason,
            Coordinator::FactoryError::Reason::Authentication);
}

TEST(DmnDiscoveryAuthSeam, AdmissionRejectionIsDistinctAndPermanent) {
  FakeIo io;
  dmn::Dmn_DiscoveryAuthResult failure;
  failure.m_reason = dmn::Dmn_DiscoveryAuthReason::Admission;
  failure.m_detail = "mac-bytes";
  ScriptedAuth auth{failure};
  int constructed{};
  const auto admitted{Coordinator::admitAuthenticated(auth, io, request(), [&] {
    return std::make_unique<CountingSession>(constructed);
  })};

  ASSERT_FALSE(admitted.has_value());
  EXPECT_EQ(constructed, 0);
  EXPECT_FALSE(admitted.error().transient);
  EXPECT_EQ(admitted.error().reason,
            Coordinator::FactoryError::Reason::Admission);
  EXPECT_FALSE(containsSecret(admitted.error().detail));
}

dmn::Dmn_DiscoveryCandidate candidate() {
  dmn::Dmn_DiscoveryCandidate value;
  value.key = {"peer", "_dmn._tcp", "local", 2};
  value.resolution = dmn::Dmn_DiscoveryResolutionState::Resolved;
  value.record_state = dmn::Dmn_DiscoveryRecordState::Monitoring;
  value.srv = dmn::Dmn_DiscoverySrvRecord{0, 0, 443, "peer.local."};
  value.hostname = "peer.local.";
  value.addresses.push_back(
      {dmn::Dmn_DiscoveryAddressFamily::IPv4, {127, 0, 0, 1}, 2});
  value.txt_state = dmn::Dmn_DiscoveryTxtState::Present;
  value.txt = {
      {'n', 'o', 'd', 'e', '=', 'n', 'o', 'd', 'e', '-', 'a'},
      {'v', 'e', 'r', 's', 'i', 'o', 'n', '=', '1'},
      {'t', 'r', 'a', 'n', 's', 'p', 'o', 'r', 't', '=', 't', 'l', 's'},
      {'a', 'u', 't', 'h', '=', 'c', 'r', 'e', 'd', 'e', 'n', 't', 'i', 'a',
       'l'}};

  return value;
}

dmn::Dmn_DiscoveryEvent added(dmn::Dmn_DiscoveryCandidate value) {
  dmn::Dmn_DiscoveryEvent event;
  event.kind = dmn::Dmn_DiscoveryEventKind::Added;
  event.key = value.key;
  event.candidate = std::move(value);

  return event;
}

TEST(DmnDiscoveryAuthSeam, AuthenticationFailureIsTypedAndSecretFree) {
  Coordinator::Policy policy{"_dmn._tcp", "local.", 2, "node-a", "1",
                             "tls",       1,        8, 128,      64};
  int constructed{};
  Coordinator coordinator{
      policy, [&](const Coordinator::Endpoint &) {
        ++constructed;
        return Coordinator::FactoryResult{
            std::unexpected(Coordinator::FactoryError{
                "secret-psk nonce mac-bytes", false,
                Coordinator::FactoryError::Reason::Authentication})};
      }};
  coordinator.start();
  coordinator.handle(added(candidate()));

  EXPECT_EQ(constructed, 1);
  EXPECT_EQ(coordinator.peerCount(), 0u);
  EXPECT_EQ(coordinator.status().kind,
            Coordinator::StatusKind::AuthenticationFailed);
  EXPECT_FALSE(containsSecret(coordinator.status().detail));
}

TEST(DmnDiscoveryAuthSeam, ReadinessIsGenerationSafe) {
  Coordinator::Policy policy{"_dmn._tcp", "local.", 2, "node-a", "1",
                             "tls",       1,        8, 128,      64};
  std::atomic<bool> firstReady{false};
  std::atomic<bool> secondReady{false};
  int closed{};
  int created{};
  std::vector<Coordinator::StatusKind> kinds;
  Coordinator coordinator{
      policy,
      [&](const Coordinator::Endpoint &) {
        ++created;
        auto &flag{created == 1 ? firstReady : secondReady};

        return Coordinator::FactoryResult{
            std::make_unique<ReadySession>(flag, closed)};
      },
      [&](const Coordinator::Status &status) { kinds.push_back(status.kind); }};
  coordinator.start();
  const auto now{std::chrono::steady_clock::time_point{}};
  coordinator.handle(added(candidate()), now);
  EXPECT_EQ(coordinator.status().kind, Coordinator::StatusKind::Admitted);
  const auto firstGeneration{coordinator.status().generation};

  coordinator.retry(now);
  EXPECT_EQ(coordinator.status().kind, Coordinator::StatusKind::Admitted);

  firstReady = true;
  coordinator.retry(now);
  EXPECT_EQ(coordinator.status().kind, Coordinator::StatusKind::Ready);
  EXPECT_EQ(coordinator.status().generation, firstGeneration);
  const auto readyCount{
      std::count(kinds.begin(), kinds.end(), Coordinator::StatusKind::Ready)};
  coordinator.retry(now);
  EXPECT_EQ(
      std::count(kinds.begin(), kinds.end(), Coordinator::StatusKind::Ready),
      readyCount);

  auto replaced{candidate()};
  replaced.txt.push_back({'r', 'e', 'p', 'l', 'a', 'c', 'e', 'd', '=', '1'});
  coordinator.handle(added(std::move(replaced)), now);
  EXPECT_EQ(closed, 1);
  EXPECT_EQ(coordinator.status().kind, Coordinator::StatusKind::Admitted);
  EXPECT_NE(coordinator.status().generation, firstGeneration);
  const auto secondGeneration{coordinator.status().generation};

  firstReady = true;
  coordinator.retry(now);
  EXPECT_EQ(coordinator.status().kind, Coordinator::StatusKind::Admitted);
  EXPECT_EQ(coordinator.status().generation, secondGeneration);

  secondReady = true;
  coordinator.retry(now);
  EXPECT_EQ(coordinator.status().kind, Coordinator::StatusKind::Ready);
  EXPECT_EQ(coordinator.status().generation, secondGeneration);
}

} // namespace
