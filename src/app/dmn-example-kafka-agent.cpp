/**
 * Copyright © 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-example-kafka-agent.cpp
 * @brief Example agent advertising a Kafka bootstrap endpoint in TXT.
 *
 * The agent advertises `_dmnkafka._tcp` with a TXT `bootstrap=<host:port>`
 * entry pointing at the real Kafka bootstrap servers, which may be a remote
 * or internet endpoint. The advertised SRV port is deliberately unrelated;
 * consumers connect to the TXT value. This mirrors the proven
 * test/dmn-test-kafka-discovery.cpp flow as a standalone program.
 *
 * The advertised value is untrusted input for consumers; production clients
 * must validate it and configure Kafka authentication and TLS separately.
 *
 * Exit status: 0 on clean SIGINT/SIGTERM shutdown, 1 on failure, 2 on usage
 * error.
 */

#include "dmn-discovery-bootstrap.hpp"
#include "dmn-discovery.hpp"
#include "dmn-runtime.hpp"

#include <cstdint>
#include <iostream>
#include <string>
#include <string_view>

namespace {

void usage(const char *program) {
  std::cerr << "usage: " << program
            << " <bootstrap host:port> [--instance NAME] [--srv-port N]\n";
}

} // namespace

int main(int argc, char *argv[]) {
  if (argc < 2) {
    usage(argv[0]);

    return 2;
  }

  const std::string bootstrap{argv[1]};
  std::string instance{"dmn-example-kafka-agent"};
  std::uint16_t srvPort{9};
  for (int i{2}; i < argc; ++i) {
    const std::string_view arg{argv[i]};
    const auto next{
        [&]() -> const char * { return i + 1 < argc ? argv[++i] : nullptr; }};
    if (arg == "--instance") {
      if (const auto *value{next()}) {
        instance = value;
      } else {
        usage(argv[0]);

        return 2;
      }
    } else if (arg == "--srv-port") {
      if (const auto *value{next()}) {
        try {
          srvPort = static_cast<std::uint16_t>(std::stoul(value));
        } catch (const std::exception &) {
          usage(argv[0]);

          return 2;
        }
      } else {
        usage(argv[0]);

        return 2;
      }
    } else {
      usage(argv[0]);

      return 2;
    }
  }

  if (auto valid{dmn::validateBootstrapEndpoint(bootstrap)}; !valid) {
    std::cerr << "kafka-agent: " << valid.error().detail << '\n';

    return 2;
  }

  auto txt{dmn::encodeDiscoveryTxtEntry("bootstrap", bootstrap)};
  if (!txt) {
    std::cerr << "kafka-agent: " << txt.error().detail << '\n';

    return 1;
  }

  auto runtime{dmn::Dmn_Runtime_Manager<>::createInstance()};
  auto client{dmn::Dmn_DiscoveryClient::create()};
  if (!client) {
    std::cerr << "kafka-agent: " << client.error().detail << '\n';

    return 1;
  }

  auto registration{(*client)->advertise(
      {{instance, "_dmnkafka._tcp", "local.", {}}, srvPort, {std::move(*txt)}},
      [](dmn::Dmn_DiscoveryRegistrationStatus) {})};
  if (!registration) {
    std::cerr << "kafka-agent: " << registration.error().detail << '\n';

    return 1;
  }

  std::cout << "kafka-agent: advertising bootstrap=" << bootstrap << " as "
            << instance << " (_dmnkafka._tcp)\n";
  std::cout << "kafka-agent: reminder - TXT is untrusted input; consumers "
               "must validate the endpoint and configure TLS/SASL themselves\n";
  std::cout.flush();

  runtime->enterMainLoop();

  static_cast<void>((*registration)->stop());
  static_cast<void>((*client)->shutdown());

  return 0;
}
