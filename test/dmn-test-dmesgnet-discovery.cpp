/**
 * Copyright © 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-test-dmesgnet-discovery.cpp
 * @brief Tests discovery admission and DMesgNet transport integration.
 */

#include "dmn-dmesgnet-discovery.hpp"

#ifdef FIU_ENABLE
#include <fiu-control.h>
#include <fiu.h>
#endif

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <future>
#include <memory>
#include <netinet/in.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

using Coordinator = dmn::Dmn_DMesgNetDiscovery;

struct FakeSession final : Coordinator::Session {
  explicit FakeSession(int &closed) : m_closed{closed} {}

  void shutdown() noexcept override { ++m_closed; }

  int &m_closed;
};

struct Fixture {
  dmn::Dmn_DiscoveryCandidate candidate() const {
    dmn::Dmn_DiscoveryCandidate c;
    c.key = {"peer", "_dmn._tcp", "local", 2};
    c.resolution = dmn::Dmn_DiscoveryResolutionState::Resolved;
    c.record_state = dmn::Dmn_DiscoveryRecordState::Monitoring;
    c.srv = dmn::Dmn_DiscoverySrvRecord{0, 0, 443, "peer.local."};
    c.hostname = "peer.local.";
    c.addresses.push_back(
        {dmn::Dmn_DiscoveryAddressFamily::IPv6,
         {0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1},
         std::nullopt});
    c.addresses.push_back(
        {dmn::Dmn_DiscoveryAddressFamily::IPv4, {127, 0, 0, 1}, 2});
    c.txt_state = dmn::Dmn_DiscoveryTxtState::Present;
    c.txt = {bytes("node=node-a"), bytes("version=1"), bytes("transport=tls"),
             bytes("auth=credential")};

    return c;
  }

  static dmn::Dmn_DiscoveryTxtEntry bytes(const std::string &value) {
    return {value.begin(), value.end()};
  }

  int m_created{};
  int m_closed{};
  Coordinator::Policy m_policy{"_dmn._tcp", "local.", 2, "node-a", "1",
                               "tls",       1,        8, 128,      64};
};

dmn::Dmn_DiscoveryEvent added(dmn::Dmn_DiscoveryCandidate candidate) {
  dmn::Dmn_DiscoveryEvent event;
  event.kind = dmn::Dmn_DiscoveryEventKind::Added;
  event.key = candidate.key;
  event.candidate = std::move(candidate);

  return event;
}

TEST(DmnDmesgNetDiscovery, ValidatesMetadataAndDeduplicates) {
  Fixture f;
  Coordinator coordinator(f.m_policy,
                          [&](const Coordinator::Endpoint &endpoint) {
                            EXPECT_EQ(endpoint.node_identity, "node-a");
                            ++f.m_created;

                            return Coordinator::FactoryResult{
                                std::make_unique<FakeSession>(f.m_closed)};
                          });
  coordinator.handle(added(f.candidate()));
  coordinator.handle(added(f.candidate()));
  EXPECT_EQ(f.m_created, 0);
  EXPECT_EQ(coordinator.peerCount(), 0u); // ignored before explicit start
  coordinator.start();
  coordinator.handle(added(f.candidate()));
  coordinator.handle(added(f.candidate()));
  EXPECT_EQ(f.m_created, 1);
  EXPECT_EQ(coordinator.peerCount(), 1u);
  auto invalid = f.candidate();
  invalid.txt[0] = Fixture::bytes("node=other");
  coordinator.handle(added(std::move(invalid)));
  EXPECT_EQ(coordinator.status().kind, Coordinator::StatusKind::Rejected);
}

TEST(DmnDmesgNetDiscovery, RemovesStaleGenerationAndClosesOnce) {
  Fixture f;
  Coordinator coordinator(f.m_policy, [&](const Coordinator::Endpoint &) {
    ++f.m_created;

    return Coordinator::FactoryResult{
        std::make_unique<FakeSession>(f.m_closed)};
  });
  coordinator.start();
  auto c = f.candidate();
  coordinator.handle(added(c));
  auto changed = c;
  changed.srv->port = 444;
  coordinator.handle(added(changed));
  EXPECT_EQ(f.m_created, 2);
  EXPECT_EQ(f.m_closed, 1);
  dmn::Dmn_DiscoveryEvent removed;
  removed.kind = dmn::Dmn_DiscoveryEventKind::Removed;
  removed.key = c.key;
  removed.candidate = c;
  coordinator.handle(std::move(removed));
  EXPECT_EQ(coordinator.peerCount(), 1u);
  removed.key = changed.key;
  removed.candidate = changed;
  coordinator.handle(std::move(removed));
  EXPECT_EQ(f.m_closed, 2);
}

TEST(DmnDmesgNetDiscovery, RemovalCancelsInFlightAdmission) {
  Fixture f;
  std::promise<void> entered;
  std::promise<void> release;
  auto released{release.get_future().share()};
  Coordinator coordinator(f.m_policy, [&](const Coordinator::Endpoint &) {
    entered.set_value();
    released.wait();

    return Coordinator::FactoryResult{
        std::make_unique<FakeSession>(f.m_closed)};
  });
  coordinator.start();
  auto candidate{f.candidate()};
  std::thread worker{[&] { coordinator.handle(added(candidate)); }};
  entered.get_future().wait();
  dmn::Dmn_DiscoveryEvent removed;
  removed.kind = dmn::Dmn_DiscoveryEventKind::Removed;
  removed.key = candidate.key;
  removed.candidate = candidate;
  coordinator.handle(std::move(removed));
  release.set_value();
  worker.join();

  EXPECT_EQ(coordinator.peerCount(), 0u);
  EXPECT_EQ(f.m_closed, 1);
}

TEST(DmnDmesgNetDiscovery, StaleRemovalDoesNotCancelReplacementInFlight) {
  Fixture f;
  std::promise<void> entered;
  std::promise<void> release;
  auto released{release.get_future().share()};
  int attempts{};
  Coordinator coordinator(f.m_policy, [&](const Coordinator::Endpoint &) {
    if (++attempts == 2) {
      entered.set_value();
      released.wait();
    }

    return Coordinator::FactoryResult{
        std::make_unique<FakeSession>(f.m_closed)};
  });
  coordinator.start();
  auto previous{f.candidate()};
  coordinator.handle(added(previous));
  auto replacement{previous};
  replacement.srv->port = 444;
  std::thread worker{[&] { coordinator.handle(added(replacement)); }};
  entered.get_future().wait();
  dmn::Dmn_DiscoveryEvent removed;
  removed.kind = dmn::Dmn_DiscoveryEventKind::Removed;
  removed.key = previous.key;
  removed.candidate = previous;
  coordinator.handle(std::move(removed));
  release.set_value();
  worker.join();

  EXPECT_EQ(coordinator.peerCount(), 1u);
  EXPECT_EQ(f.m_closed, 1);
}

TEST(DmnDmesgNetDiscovery, RejectsChangedInvalidEndpointAndClosesPeer) {
  Fixture f;
  Coordinator coordinator(f.m_policy, [&](const Coordinator::Endpoint &) {
    ++f.m_created;

    return Coordinator::FactoryResult{
        std::make_unique<FakeSession>(f.m_closed)};
  });
  coordinator.start();
  auto candidate{f.candidate()};
  coordinator.handle(added(candidate));
  ASSERT_EQ(coordinator.peerCount(), 1u);

  candidate.record_state = dmn::Dmn_DiscoveryRecordState::MonitoringIncomplete;
  dmn::Dmn_DiscoveryEvent changed;
  changed.kind = dmn::Dmn_DiscoveryEventKind::Changed;
  changed.key = candidate.key;
  changed.candidate = candidate;
  coordinator.handle(std::move(changed));

  EXPECT_EQ(coordinator.status().kind, Coordinator::StatusKind::Rejected);
  EXPECT_EQ(coordinator.peerCount(), 0u);
  EXPECT_EQ(f.m_closed, 1);
}

TEST(DmnDmesgNetDiscovery, EnforcesCapacityAndShutdownLifecycle) {
  Fixture f;
  f.m_policy.max_peers = 1;
  Coordinator coordinator(f.m_policy, [&](const Coordinator::Endpoint &) {
    ++f.m_created;

    return Coordinator::FactoryResult{
        std::make_unique<FakeSession>(f.m_closed)};
  });
  coordinator.start();
  coordinator.handle(added(f.candidate()));
  auto second = f.candidate();
  second.key.instance = "second";
  coordinator.handle(added(second));
  EXPECT_EQ(coordinator.status().kind, Coordinator::StatusKind::Capacity);
  EXPECT_EQ(coordinator.peerCount(), 1u);
  coordinator.shutdown();
  EXPECT_FALSE(coordinator.running());
  EXPECT_EQ(f.m_closed, 1);
  coordinator.handle(added(second));
  EXPECT_EQ(f.m_created, 1);
}

TEST(DmnDmesgNetDiscovery, ConcurrentAdmissionsRespectPeerCapacity) {
  Fixture f;
  f.m_policy.max_peers = 1;
  std::barrier entered{3};
  Coordinator coordinator(f.m_policy, [&](const Coordinator::Endpoint &) {
    entered.arrive_and_wait();

    return Coordinator::FactoryResult{
        std::make_unique<FakeSession>(f.m_closed)};
  });
  coordinator.start();
  auto first{f.candidate()};
  auto second{first};
  second.key.instance = "second";
  std::thread firstWorker{[&] { coordinator.handle(added(first)); }};
  std::thread secondWorker{[&] { coordinator.handle(added(second)); }};
  entered.arrive_and_wait();
  firstWorker.join();
  secondWorker.join();

  EXPECT_EQ(coordinator.peerCount(), 1u);
  EXPECT_EQ(f.m_closed, 1);
}

TEST(DmnDmesgNetDiscovery, CapacityRejectionInvalidatesOlderAdmission) {
  Fixture f;
  f.m_policy.max_peers = 1;
  std::promise<void> entered;
  std::promise<void> release;
  auto released{release.get_future().share()};
  Coordinator coordinator(f.m_policy, [&](const Coordinator::Endpoint &peer) {
    if (peer.key.instance == "peer") {
      entered.set_value();
      released.wait();
    }

    return Coordinator::FactoryResult{
        std::make_unique<FakeSession>(f.m_closed)};
  });
  coordinator.start();
  auto first{f.candidate()};
  std::thread worker{[&] { coordinator.handle(added(first)); }};
  entered.get_future().wait();
  auto second{first};
  second.key.instance = "second";
  coordinator.handle(added(second));
  auto replacement{first};
  replacement.srv->port = 444;
  coordinator.handle(added(replacement));
  dmn::Dmn_DiscoveryEvent removed;
  removed.kind = dmn::Dmn_DiscoveryEventKind::Removed;
  removed.key = second.key;
  removed.candidate = second;
  coordinator.handle(std::move(removed));
  release.set_value();
  worker.join();

  EXPECT_EQ(coordinator.peerCount(), 0u);
  EXPECT_EQ(f.m_closed, 2);
}

TEST(DmnDmesgNetDiscovery, RetriesTransientFactoryFailuresWithCallerTime) {
  Fixture f;
  f.m_policy.retry_delay = std::chrono::milliseconds{10};
  f.m_policy.max_retries = 2;
  std::size_t attempts{};
  Coordinator coordinator(f.m_policy, [&](const Coordinator::Endpoint &) {
    ++attempts;
    if (attempts == 1) {
      return Coordinator::FactoryResult{
          std::unexpected(Coordinator::FactoryError{"temporary", true})};
    }

    return Coordinator::FactoryResult{
        std::make_unique<FakeSession>(f.m_closed)};
  });

  coordinator.start();
  const auto start = std::chrono::steady_clock::time_point{};
  coordinator.handle(added(f.candidate()), start);
  EXPECT_EQ(coordinator.status().kind, Coordinator::StatusKind::RetryScheduled);
  EXPECT_EQ(coordinator.peerCount(), 0u);

  coordinator.retry(start + std::chrono::milliseconds{9});
  EXPECT_EQ(attempts, 1u);
  coordinator.retry(start + std::chrono::milliseconds{10});
  EXPECT_EQ(attempts, 2u);
  EXPECT_EQ(coordinator.status().kind, Coordinator::StatusKind::Ready);
  EXPECT_EQ(coordinator.peerCount(), 1u);
}

TEST(DmnDmesgNetDiscovery, RetryDeadlineSaturatesAtClockLimits) {
  using Clock = std::chrono::steady_clock;
  struct Case {
    bool m_positive;
    std::chrono::milliseconds m_delay;
    Clock::time_point m_now;
  };
  const std::array cases{
      Case{true, std::chrono::milliseconds::max(), Clock::time_point{}},
      Case{false, std::chrono::milliseconds::min(), Clock::time_point{}},
      Case{true, std::chrono::milliseconds{2},
           Clock::time_point::max() - std::chrono::milliseconds{1}},
      Case{false, std::chrono::milliseconds{-2},
           Clock::time_point::min() + std::chrono::milliseconds{1}},
  };
  for (const auto &testCase : cases) {
    Fixture f;
    f.m_policy.retry_delay = testCase.m_delay;
    int attempts{};
    Coordinator coordinator(f.m_policy, [&](const Coordinator::Endpoint &) {
      if (++attempts == 1) {
        return Coordinator::FactoryResult{
            std::unexpected(Coordinator::FactoryError{"temporary", true})};
      }

      return Coordinator::FactoryResult{
          std::make_unique<FakeSession>(f.m_closed)};
    });
    coordinator.start();
    coordinator.handle(added(f.candidate()), testCase.m_now);
    if (testCase.m_positive) {
      coordinator.retry(Clock::time_point::max() - Clock::duration{1});
      EXPECT_EQ(attempts, 1);
    }

    coordinator.retry(testCase.m_positive ? Clock::time_point::max()
                                          : Clock::time_point::min());
    EXPECT_EQ(attempts, 2);
    EXPECT_EQ(coordinator.peerCount(), 1u);
  }
}

TEST(DmnDmesgNetDiscovery, RetryCannotExceedPeerCapacity) {
  Fixture f;
  f.m_policy.max_peers = 1;
  int attempts{};
  Coordinator coordinator(f.m_policy, [&](const Coordinator::Endpoint &) {
    if (++attempts == 1) {
      return Coordinator::FactoryResult{
          std::unexpected(Coordinator::FactoryError{"temporary", true})};
    }

    return Coordinator::FactoryResult{
        std::make_unique<FakeSession>(f.m_closed)};
  });
  coordinator.start();
  const auto now{std::chrono::steady_clock::time_point{}};
  auto first{f.candidate()};
  coordinator.handle(added(first), now);
  auto second{first};
  second.key.instance = "second";
  coordinator.handle(added(second), now);
  coordinator.retry(now + f.m_policy.retry_delay);

  EXPECT_EQ(coordinator.peerCount(), 1u);
  EXPECT_EQ(coordinator.status().kind, Coordinator::StatusKind::Capacity);
  EXPECT_EQ(f.m_closed, 1);
}

TEST(DmnDmesgNetDiscovery, RejectsNullFactorySessions) {
  for (const bool onRetry : {false, true}) {
    Fixture f;
    int attempts{};
    Coordinator coordinator(f.m_policy, [&](const Coordinator::Endpoint &) {
      if (onRetry && ++attempts == 1) {
        return Coordinator::FactoryResult{
            std::unexpected(Coordinator::FactoryError{"temporary", true})};
      }

      return Coordinator::FactoryResult{
          std::unique_ptr<Coordinator::Session>{}};
    });
    coordinator.start();
    const auto now{std::chrono::steady_clock::time_point{}};
    coordinator.handle(added(f.candidate()), now);
    if (onRetry) {
      coordinator.retry(now + f.m_policy.retry_delay);
    }

    EXPECT_EQ(coordinator.peerCount(), 0u);
    EXPECT_EQ(coordinator.status().kind,
              onRetry ? Coordinator::StatusKind::RetryExhausted
                      : Coordinator::StatusKind::FactoryFailure);
  }
}

TEST(DmnDmesgNetDiscovery, StaleRemovalDoesNotCancelReplacementRetry) {
  Fixture f;
  int attempts{};
  Coordinator coordinator(f.m_policy, [&](const Coordinator::Endpoint &) {
    if (++attempts <= 2) {
      return Coordinator::FactoryResult{
          std::unexpected(Coordinator::FactoryError{"temporary", true})};
    }

    return Coordinator::FactoryResult{
        std::make_unique<FakeSession>(f.m_closed)};
  });
  coordinator.start();
  const auto now{std::chrono::steady_clock::time_point{}};
  auto previous{f.candidate()};
  coordinator.handle(added(previous), now);
  auto replacement{previous};
  replacement.srv->port = 444;
  coordinator.handle(added(replacement), now);
  dmn::Dmn_DiscoveryEvent removed;
  removed.kind = dmn::Dmn_DiscoveryEventKind::Removed;
  removed.key = previous.key;
  removed.candidate = previous;
  coordinator.handle(std::move(removed));
  coordinator.retry(now + f.m_policy.retry_delay);

  EXPECT_EQ(attempts, 3);
  EXPECT_EQ(coordinator.peerCount(), 1u);
}

TEST(DmnDmesgNetDiscovery, IgnoresStaleSessionLossAndNotifiesStatus) {
  Fixture f;
  std::vector<Coordinator::StatusKind> statuses;
  Coordinator coordinator(
      f.m_policy,
      [&](const Coordinator::Endpoint &) {
        return Coordinator::FactoryResult{
            std::make_unique<FakeSession>(f.m_closed)};
      },
      [&](const Coordinator::Status &status) {
        statuses.push_back(status.kind);
      });

  coordinator.start();
  coordinator.handle(added(f.candidate()));
  const auto generation = coordinator.status().generation;
  ASSERT_NE(generation, 0u);
  coordinator.sessionLost(f.candidate().key, generation + 1, true,
                          std::chrono::steady_clock::time_point{});
  EXPECT_EQ(coordinator.peerCount(), 1u);
  coordinator.sessionLost(f.candidate().key, generation, false,
                          std::chrono::steady_clock::time_point{});
  EXPECT_EQ(coordinator.peerCount(), 0u);
  EXPECT_EQ(f.m_closed, 1);
  ASSERT_GE(statuses.size(), 3u);
  EXPECT_EQ(statuses.front(), Coordinator::StatusKind::Started);
  EXPECT_EQ(statuses.back(), Coordinator::StatusKind::SessionLost);
}

#ifdef FIU_ENABLE
TEST(DmnDmesgNetDiscovery, ClosesConnectedSocketWhenSessionAllocationFails) {
  struct Socket {
    explicit Socket(int fd) : m_fd{fd} {}
    ~Socket() {
      if (m_fd >= 0) {
        ::close(m_fd);
      }
    }

    Socket(const Socket &) = delete;
    Socket &operator=(const Socket &) = delete;
    Socket(Socket &&) = delete;
    Socket &operator=(Socket &&) = delete;

    int m_fd;
  };
  Socket listener{::socket(AF_INET, SOCK_STREAM, 0)};
  ASSERT_GE(listener.m_fd, 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  ASSERT_EQ(::bind(listener.m_fd, reinterpret_cast<const sockaddr *>(&address),
                   sizeof(address)),
            0);
  ASSERT_EQ(::listen(listener.m_fd, 1), 0);
  socklen_t addressSize{sizeof(address)};
  ASSERT_EQ(::getsockname(listener.m_fd, reinterpret_cast<sockaddr *>(&address),
                          &addressSize),
            0);

  Coordinator::Endpoint endpoint;
  endpoint.address = {
      dmn::Dmn_DiscoveryAddressFamily::IPv4, {127, 0, 0, 1}, {}};
  endpoint.port = ntohs(address.sin_port);
  auto factory{Coordinator::EnvironmentTrusted::factory("node-a")};
  ASSERT_EQ(fiu_init(0), 0);
  for (const char *point : {"dmn/discovery/dmesgnet/session-allocation",
                            "dmn/discovery/dmesgnet/network-allocation"}) {
    ASSERT_EQ(fiu_enable(point, 1, nullptr, FIU_ONETIME), 0);
    const auto result{factory(endpoint)};
    EXPECT_FALSE(result);
    EXPECT_EQ(fiu_fail(point), 0);

    pollfd pending{listener.m_fd, POLLIN, 0};
    ASSERT_GT(::poll(&pending, 1, 2000), 0);
    ASSERT_NE(pending.revents & POLLIN, 0);
    Socket connection{::accept(listener.m_fd, nullptr, nullptr)};
    ASSERT_GE(connection.m_fd, 0);
    pollfd closed{connection.m_fd, POLLIN, 0};
    ASSERT_GT(::poll(&closed, 1, 2000), 0);
    char byte{};
    EXPECT_EQ(::recv(connection.m_fd, &byte, 1, MSG_DONTWAIT), 0);
  }
}
#endif

TEST(DmnDmesgNetDiscovery, EnvironmentTrustedAdapterFramesLoopbackDmesgNet) {
  const auto listener{::socket(AF_INET, SOCK_STREAM, 0)};
  ASSERT_GE(listener, 0);

  int reuse{1};
  ASSERT_EQ(
      ::setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)),
      0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = 0;
  ASSERT_EQ(::bind(listener, reinterpret_cast<const sockaddr *>(&address),
                   sizeof(address)),
            0);
  ASSERT_EQ(::listen(listener, 1), 0);
  socklen_t address_size{sizeof(address)};
  ASSERT_EQ(::getsockname(listener, reinterpret_cast<sockaddr *>(&address),
                          &address_size),
            0);

  std::atomic_bool received{false};
  std::thread server{[&] {
    pollfd wait{listener, POLLIN, 0};
    if (::poll(&wait, 1, 2000) <= 0) {
      return;
    }

    const auto connection{::accept(listener, nullptr, nullptr)};
    if (connection < 0) {
      return;
    }

    std::array<std::uint8_t, sizeof(std::uint32_t)> header{};
    const auto header_size{
        ::recv(connection, header.data(), header.size(), MSG_WAITALL)};
    if (header_size != static_cast<ssize_t>(header.size())) {
      ::close(connection);

      return;
    }

    std::uint32_t network_size{};
    std::memcpy(&network_size, header.data(), sizeof(network_size));
    const auto size{ntohl(network_size)};
    std::vector<char> frame(size);
    const auto frame_size{
        size == 0 ? 0 : ::recv(connection, frame.data(), size, MSG_WAITALL)};
    received = frame_size == static_cast<ssize_t>(size);
    std::array<char, 256> drain{};
    while (::recv(connection, drain.data(), drain.size(), 0) > 0) {
    }
    ::close(connection);
  }};

  Fixture f;
  f.m_policy.transport = "tcp";
  auto candidate{f.candidate()};
  candidate.srv->port = ntohs(address.sin_port);
  candidate.txt[2] = Fixture::bytes("transport=tcp");

  Coordinator coordinator(f.m_policy,
                          Coordinator::EnvironmentTrusted::factory("node-a"));
  coordinator.start();
  coordinator.handle(added(std::move(candidate)));
  EXPECT_EQ(coordinator.status().kind,
            Coordinator::StatusKind::ConnectedUnverified);
  EXPECT_EQ(coordinator.peerCount(), 1u);
  auto handler{coordinator.openHandler(
      dmn::Dmn_DiscoveryServiceKey{"peer", "_dmn._tcp", "local", 2}, "loopback",
      "hello")};
  ASSERT_TRUE(handler.has_value());
  dmn::DMesgPb message;
  message.set_topic("hello");
  message.set_type(dmn::DMesgTypePb::message);
  message.set_sourceidentifier("node-a");
  message.mutable_body()->set_message("hello");
  (*handler)->write(message);

  const auto deadline{std::chrono::steady_clock::now() +
                      std::chrono::seconds{2}};
  while (!received && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds{10});
  }

  coordinator.shutdown();

  server.join();
  ::close(listener);
  EXPECT_TRUE(received);
}

} // namespace
