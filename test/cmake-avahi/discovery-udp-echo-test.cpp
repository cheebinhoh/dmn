/**
 * Copyright © 2026 Chee Bin HOH. All rights reserved.
 *
 * @file discovery-udp-echo-test.cpp
 * @brief Same-host discovery and UDP echo integration test.
 */

#include <dmn-discovery.hpp>
#include <dmn-proc.hpp>
#include <dmn-socket.hpp>

#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <syncstream>
#include <system_error>
#include <thread>
#include <vector>

namespace {
using namespace dmn;
using namespace std::chrono_literals;

constexpr std::string_view kType{"_dmnecho._udp"};
constexpr auto kDiscoveryTimeout{15s};
constexpr auto kTestTimeout{30s};
const std::array<std::string, 4> kMessages{
    "first", "", std::string{"binary\0message", 14}, "last"};

void check(bool value, const std::string &message) {
  if (!value) {
    throw std::runtime_error{message};
  }
}

template <typename Result>
void checkResult(const Result &result, std::string_view operation) {
  if (!result) {
    throw std::runtime_error{std::string{operation} + ": " +
                             result.error().detail};
  }
}

struct BoundSocket {
  std::unique_ptr<Dmn_Socket> m_socket;
  std::uint16_t m_port;
};

BoundSocket bindAvailable(std::string_view address, unsigned seed) {
  constexpr unsigned first{20000};
  constexpr unsigned count{40000};
  for (unsigned offset{0}; offset < count; ++offset) {
    const auto port{
        static_cast<std::uint16_t>(first + (seed + offset) % count)};
    try {
      return {std::make_unique<Dmn_Socket>(address, port), port};
    } catch (const std::system_error &error) {
      if (error.code() != std::errc::address_in_use) {
        throw;
      }
    }
  }

  throw std::runtime_error{"no available UDP port"};
}

struct Shared {
  std::atomic<bool> m_cancel{false};
  std::atomic<bool> m_server_done{false};
  std::atomic<bool> m_client_done{false};
  std::atomic<bool> m_reply_dropped{false};
};

struct Completion {
  ~Completion() { m_done = true; }

  std::atomic<bool> &m_done;
};

void checkCancelled(const Shared &shared) {
  check(!shared.m_cancel, "test cancelled");
}

template <typename Predicate>
void waitUntil(const Shared &shared, Predicate predicate,
               std::string_view message) {
  const auto deadline{std::chrono::steady_clock::now() + kDiscoveryTimeout};
  while (std::chrono::steady_clock::now() < deadline) {
    checkCancelled(shared);
    if (predicate()) {
      return;
    }

    std::this_thread::sleep_for(20ms);
  }

  throw std::runtime_error{std::string{message}};
}

std::unique_ptr<Dmn_DiscoveryClient> makeClient() {
  auto result{Dmn_DiscoveryClient::create()};
  checkResult(result, "create discovery client");

  return std::move(*result);
}

void serve(Shared &shared, Dmn_Socket &receiver, std::uint16_t serverPort,
           std::uint16_t replyPort, const std::string &instance,
           bool dropReply) {
  Completion done{shared.m_server_done};
  auto client{makeClient()};
  auto result{client->advertise(
      {{instance, std::string{kType}, "local.", {}}, serverPort, {}},
      [](Dmn_DiscoveryRegistrationStatus) {})};
  checkResult(result, "advertise");
  auto registration{std::move(*result)};
  waitUntil(
      shared,
      [&] {
        const auto status{registration->status()};
        checkResult(status, "registration status");
        check(status->state == Dmn_DiscoveryRegistrationState::Registering ||
                  status->state ==
                      Dmn_DiscoveryRegistrationState::Unavailable ||
                  status->state == Dmn_DiscoveryRegistrationState::Established,
              status->error ? status->error->detail : "registration failed");

        return status->state == Dmn_DiscoveryRegistrationState::Established;
      },
      "registration timed out");
  std::osyncstream(std::cout)
      << "server: established UDP service on port " << serverPort << std::endl;

  Dmn_Socket reply{"127.0.0.1", replyPort, true};
  for (std::size_t i{0}; i < kMessages.size(); ++i) {
    checkCancelled(shared);
    const auto message{receiver.read()};
    checkCancelled(shared);
    check(message.has_value(), "server read returned no datagram");
    if (dropReply && i == 0) {
      shared.m_reply_dropped = true;
      std::osyncstream(std::cout)
          << "server: intentionally dropped reply" << std::endl;
      break;
    }

    reply.write(*message);
    std::osyncstream(std::cout)
        << "server: echoed message " << i + 1 << std::endl;
  }

  checkResult(registration->stop(), "stop registration");
  checkResult(client->shutdown(), "shutdown server discovery client");
}

std::optional<std::string> ipv4(const Dmn_DiscoveryCandidate &candidate) {
  for (const auto &address : candidate.addresses) {
    if (address.family == Dmn_DiscoveryAddressFamily::IPv4 &&
        address.bytes.size() == 4 && address.bytes[0] != 0 &&
        address.bytes[0] < 224) {
      return std::to_string(address.bytes[0]) + "." +
             std::to_string(address.bytes[1]) + "." +
             std::to_string(address.bytes[2]) + "." +
             std::to_string(address.bytes[3]);
    }
  }

  return {};
}

void browseAndEcho(Shared &shared, Dmn_Socket &receiver,
                   std::uint16_t serverPort, const std::string &instance) {
  Completion done{shared.m_client_done};
  auto client{makeClient()};
  Dmn_DiscoveryQuery query;
  query.service_type = kType;
  query.address_families = {Dmn_DiscoveryAddressFamily::IPv4};
  auto result{client->browse(std::move(query), [](Dmn_DiscoveryEvent) {})};
  checkResult(result, "browse");
  auto browser{std::move(*result)};
  std::optional<std::string> address;
  std::uint16_t port{};
  waitUntil(
      shared,
      [&] {
        const auto snapshot{browser->snapshot()};
        checkResult(snapshot, "browser snapshot");
        check(snapshot->state == Dmn_DiscoveryBrowserState::Running ||
                  snapshot->state ==
                      Dmn_DiscoveryBrowserState::BackendUnavailable,
              snapshot->error ? snapshot->error->detail : "browser failed");
        for (const auto &candidate : snapshot->candidates) {
          if (candidate.key.instance == instance && candidate.srv &&
              candidate.srv->port == serverPort) {
            address = ipv4(candidate);
            if (address) {
              port = candidate.srv->port;

              return true;
            }
          }
        }

        return false;
      },
      "discovery and IPv4 resolution timed out");
  std::osyncstream(std::cout)
      << "client: discovered " << *address << ":" << port << std::endl;
  Dmn_Socket sender{*address, port, true};
  for (std::size_t i{0}; i < kMessages.size(); ++i) {
    checkCancelled(shared);
    sender.write(kMessages[i]);
    const auto reply{receiver.read()};
    checkCancelled(shared);
    check(reply.has_value() && *reply == kMessages[i],
          "echo mismatch for message " + std::to_string(i + 1));
    std::osyncstream(std::cout)
        << "client: verified message " << i + 1 << std::endl;
  }

  checkResult(browser->stop(), "stop browser");
  checkResult(client->shutdown(), "shutdown client discovery client");
}

void run(bool dropReply) {
  const auto seed{
      static_cast<unsigned>(
          std::chrono::steady_clock::now().time_since_epoch().count()) ^
      static_cast<unsigned>(getpid())};
  auto server{bindAvailable("", seed)};
  auto receiver{bindAvailable("127.0.0.1", seed + 1)};
  const std::string instance{"dmn-echo-" + std::to_string(getpid()) + "-" +
                             std::to_string(seed)};
  Shared shared;
  const auto policy{Dmn_Proc::ExceptionPolicy::kCaptureAndRethrowFromWait};
  Dmn_Proc serverWorker{"udp-echo-server",
                        [&] {
                          serve(shared, *server.m_socket, server.m_port,
                                receiver.m_port, instance, dropReply);
                        },
                        policy};
  Dmn_Proc clientWorker{"udp-echo-client",
                        [&] {
                          browseAndEcho(shared, *receiver.m_socket,
                                        server.m_port, instance);
                        },
                        policy};
  check(serverWorker.exec(), "could not start server worker");
  check(clientWorker.exec(), "could not start client worker");

  std::exception_ptr failure;
  const auto deadline{std::chrono::steady_clock::now() + kTestTimeout};
  std::optional<std::chrono::steady_clock::time_point> droppedDeadline;
  std::optional<std::chrono::steady_clock::time_point> cleanupDeadline;
  while (serverWorker.isJoinable() || clientWorker.isJoinable()) {
    const auto joinCompleted = [&](Dmn_Proc &worker,
                                   const std::atomic<bool> &done) {
      if (done && worker.isJoinable()) {
        try {
          check(worker.wait(), "worker join failed");
        } catch (const std::exception &) {
          if (!failure) {
            failure = std::current_exception();
          }
        }
      }
    };
    joinCompleted(serverWorker, shared.m_server_done);
    joinCompleted(clientWorker, shared.m_client_done);
    const auto now{std::chrono::steady_clock::now()};
    if (shared.m_reply_dropped && !droppedDeadline) {
      droppedDeadline = now + 2s;
    }

    if (!failure && droppedDeadline && now >= *droppedDeadline) {
      failure = std::make_exception_ptr(
          std::runtime_error{"datagram exchange timed out"});
    } else if (!failure && now >= deadline) {
      failure = std::make_exception_ptr(
          std::runtime_error{"test deadline timed out"});
    }

    if (failure && !cleanupDeadline) {
      shared.m_cancel = true;
      Dmn_Socket wakeServer{"127.0.0.1", server.m_port, true};
      Dmn_Socket wakeClient{"127.0.0.1", receiver.m_port, true};
      wakeServer.write("cancel");
      wakeClient.write("cancel");
      cleanupDeadline = now + 5s;
      std::cerr << "test: cancelling workers and waking UDP reads" << std::endl;
    }

    if (cleanupDeadline && now >= *cleanupDeadline) {
      throw std::runtime_error{"worker cleanup timed out"};
    }

    if (serverWorker.isJoinable() || clientWorker.isJoinable()) {
      std::this_thread::sleep_for(10ms);
    }
  }

  if (failure) {
    std::rethrow_exception(failure);
  }
}
} // namespace

int main(int argc, char **argv) {
  const bool verifyTimeout{argc == 2 &&
                           std::string_view{argv[1]} == "--verify-timeout"};
  try {
    check(argc == 1 || verifyTimeout,
          "usage: discovery-udp-echo-test [--verify-timeout]");
    run(verifyTimeout);
    check(!verifyTimeout, "dropped reply did not time out");

    return 0;
  } catch (const std::exception &error) {
    if (verifyTimeout &&
        std::string_view{error.what()} == "datagram exchange timed out") {
      std::cout << "test: expected dropped-reply timeout observed" << std::endl;

      return 0;
    }

    std::cerr << "UDP echo test failed: " << error.what() << std::endl;

    return 1;
  }
}
