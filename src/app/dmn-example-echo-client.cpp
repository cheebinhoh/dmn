/**
 * Copyright © 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-example-echo-client.cpp
 * @brief Example client that discovers the UDP echo agent and verifies
 * echoed messages.
 *
 * The client resolves the advertised `_dmnecho._udp` service's TXT
 * `bootstrap` endpoint with resolveFirstDiscoveryBootstrap(), then sends each
 * message as `<reply-port>|<payload>` and waits for the agent to echo the
 * payload back to the client's reply socket.
 *
 * The discovered TXT endpoint is untrusted peer input; this example validates
 * its format and uses it only on loopback.
 *
 * Exit status: 0 when every message echoed correctly, 1 on failure, 2 on
 * usage error, 3 when no agent was discovered before the deadline.
 */

#include "dmn-discovery-bootstrap.hpp"
#include "dmn-socket.hpp"

#include <chrono>
#include <cstdint>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

using namespace std::chrono_literals;

constexpr std::string_view kDefaultType{"_dmnecho._udp"};
constexpr std::uint16_t kFirstReplyPort{48000};

void usage(const char *program) {
  std::cerr << "usage: " << program
            << " [--instance NAME] [--type SERVICE-TYPE] [--timeout MS]"
               " [MESSAGE ...]\n";
}

} // namespace

int main(int argc, char *argv[]) {
  std::string instance{};
  std::string type{kDefaultType};
  std::chrono::milliseconds timeout{10000};
  std::vector<std::string> messages{};
  for (int i{1}; i < argc; ++i) {
    const std::string_view arg{argv[i]};
    const auto next{
        [&]() -> const char * { return i + 1 < argc ? argv[++i] : nullptr; }};
    if (arg == "--instance" || arg == "--type") {
      const auto *value{next()};
      if (!value) {
        usage(argv[0]);

        return 2;
      }

      (arg == "--instance" ? instance : type) = value;
    } else if (arg == "--timeout") {
      const auto *value{next()};
      if (!value) {
        usage(argv[0]);

        return 2;
      }

      try {
        timeout = std::chrono::milliseconds{std::stoul(value)};
      } catch (const std::exception &) {
        usage(argv[0]);

        return 2;
      }
    } else if (!arg.empty() && arg.front() == '-') {
      usage(argv[0]);

      return 2;
    } else {
      messages.emplace_back(arg);
    }
  }

  if (messages.empty()) {
    messages = {"hello", "dmn", "echo"};
  }

  dmn::Dmn_DiscoveryBootstrapRequest request{};
  request.service_type = type;
  request.instance = instance;
  request.txt_key = "bootstrap";
  request.timeout = timeout;
  const auto discovered{dmn::resolveFirstDiscoveryBootstrap(request)};
  if (!discovered) {
    std::cerr << "echo-client: " << discovered.error().detail << '\n';

    return discovered.error().kind == dmn::Dmn_DiscoveryErrorKind::Resolution
               ? 3
               : 1;
  }

  if (!discovered->value ||
      !dmn::validateBootstrapEndpoint(*discovered->value)) {
    std::cerr << "echo-client: discovered agent has no valid bootstrap TXT\n";

    return 1;
  }

  const auto &endpoint{*discovered->value};
  const auto separator{endpoint.rfind(':')};
  const auto host{endpoint.substr(0, separator)};
  const auto port{std::stoul(endpoint.substr(separator + 1))};
  std::cout << "echo-client: discovered " << discovered->candidate.key.instance
            << " at " << endpoint << '\n';

  std::optional<dmn::Dmn_Socket> receiver{};
  std::uint16_t replyPort{kFirstReplyPort};
  for (unsigned attempts{0}; attempts < 1000 && !receiver; ++attempts) {
    try {
      receiver.emplace("127.0.0.1", replyPort);
    } catch (const std::system_error &error) {
      if (error.code() != std::errc::address_in_use) {
        throw;
      }

      ++replyPort;
    }
  }

  if (!receiver) {
    std::cerr << "echo-client: no available UDP reply port\n";

    return 1;
  }

  dmn::Dmn_Socket sender{host, static_cast<int>(port), true};
  for (std::size_t i{0}; i < messages.size(); ++i) {
    sender.write(std::to_string(replyPort) + "|" + messages[i]);
    const auto reply{receiver->read()};
    if (!reply || *reply != messages[i]) {
      std::cerr << "echo-client: echo mismatch for message " << i + 1 << '\n';

      return 1;
    }

    std::cout << "echo-client: verified message " << i + 1 << '\n';
  }

  return 0;
}
