/**
 * Copyright © 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-example-echo-agent.cpp
 * @brief Example agent advertising a UDP echo service for discovery.
 *
 * The agent binds a UDP socket, advertises `_dmnecho._udp` with a TXT
 * `bootstrap=127.0.0.1:<port>` entry, and echoes datagrams back to the reply
 * port the client prefixes as `<reply-port>|<payload>`. This mirrors the
 * proven test/cmake-avahi/discovery-udp-echo-test.cpp flow as a small
 * standalone program.
 *
 * Exit status: 0 on clean SIGINT/SIGTERM shutdown, 1 on failure, 2 on usage
 * error.
 */

#include "dmn-discovery-bootstrap.hpp"
#include "dmn-discovery.hpp"
#include "dmn-proc.hpp"
#include "dmn-runtime.hpp"
#include "dmn-socket.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace {

using namespace std::chrono_literals;

constexpr std::string_view kDefaultType{"_dmnecho._udp"};
constexpr std::uint16_t kFirstPort{47000};

void usage(const char *program) {
  std::cerr << "usage: " << program
            << " [--port N] [--instance NAME] [--type SERVICE-TYPE]\n";
}

std::optional<std::uint16_t> parsePort(std::string_view text) {
  try {
    const auto value{std::stoul(std::string{text})};
    if (value == 0 || value > 65535) {
      return {};
    }

    return static_cast<std::uint16_t>(value);
  } catch (const std::exception &) {
    return {};
  }
}

} // namespace

int main(int argc, char *argv[]) {
  std::uint16_t port{kFirstPort};
  std::string instance{"dmn-example-echo-agent"};
  std::string type{kDefaultType};
  for (int i{1}; i < argc; ++i) {
    const std::string_view arg{argv[i]};
    const auto next{
        [&]() -> const char * { return i + 1 < argc ? argv[++i] : nullptr; }};
    if (arg == "--port") {
      const auto *value{next()};
      const auto parsed{value ? parsePort(value) : std::nullopt};
      if (!parsed) {
        usage(argv[0]);

        return 2;
      }

      port = *parsed;
    } else if (arg == "--instance") {
      if (const auto *value{next()}) {
        instance = value;
      } else {
        usage(argv[0]);

        return 2;
      }
    } else if (arg == "--type") {
      if (const auto *value{next()}) {
        type = value;
      } else {
        usage(argv[0]);

        return 2;
      }
    } else {
      usage(argv[0]);

      return 2;
    }
  }

  std::optional<dmn::Dmn_Socket> socket{};
  for (unsigned attempts{0}; attempts < 1000 && !socket; ++attempts) {
    try {
      socket.emplace("127.0.0.1", port);
    } catch (const std::system_error &error) {
      if (error.code() != std::errc::address_in_use) {
        throw;
      }

      ++port;
    }
  }

  if (!socket) {
    std::cerr << "echo-agent: no available UDP port\n";

    return 1;
  }

  auto txt{dmn::encodeDiscoveryTxtEntry("bootstrap",
                                        "127.0.0.1:" + std::to_string(port))};
  if (!txt) {
    std::cerr << "echo-agent: " << txt.error().detail << '\n';

    return 1;
  }

  auto runtime{dmn::Dmn_Runtime_Manager<>::createInstance()};
  auto client{dmn::Dmn_DiscoveryClient::create()};
  if (!client) {
    std::cerr << "echo-agent: " << client.error().detail << '\n';

    return 1;
  }

  auto registration{(*client)->advertise(
      {{instance, type, "local.", {}}, port, {std::move(*txt)}},
      [](dmn::Dmn_DiscoveryRegistrationStatus) {})};
  if (!registration) {
    std::cerr << "echo-agent: " << registration.error().detail << '\n';

    return 1;
  }

  std::atomic<bool> cancel{false};
  dmn::Dmn_Proc worker{
      "udp-echo-agent",
      [&] {
        while (!cancel.load()) {
          const auto datagram{socket->read()};
          if (!datagram) {
            continue;
          }

          const auto separator{datagram->find('|')};
          const auto replyPort{
              separator == std::string::npos
                  ? std::nullopt
                  : parsePort(
                        std::string_view{*datagram}.substr(0, separator))};
          if (!replyPort) {
            continue;
          }

          dmn::Dmn_Socket reply{"127.0.0.1", *replyPort, true};
          reply.write(datagram->substr(separator + 1));
        }
      },
      dmn::Dmn_Proc::ExceptionPolicy::kCaptureAndRethrowFromWait};
  if (!worker.exec()) {
    std::cerr << "echo-agent: could not start the echo worker\n";

    return 1;
  }

  std::cout << "echo-agent: advertising " << instance << " (" << type
            << ") on 127.0.0.1:" << port << '\n';
  std::cout.flush();

  runtime->enterMainLoop();

  cancel = true;
  dmn::Dmn_Socket wake{"127.0.0.1", port, true};
  wake.write("0|");
  try {
    static_cast<void>(worker.wait());
  } catch (const std::exception &error) {
    std::cerr << "echo-agent: worker failed: " << error.what() << '\n';
  }

  static_cast<void>((*registration)->stop());
  static_cast<void>((*client)->shutdown());

  return 0;
}
