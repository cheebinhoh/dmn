/**
 * Copyright © 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-discover-cli.cpp
 * @brief Diagnostic DNS-SD browse, resolve, and advertise command line tool.
 *
 * dmn-discover is the adoption wedge of the discover-then-connect bootstrap
 * MVP (docs/specs/dmn-discover-bootstrap-spec.md): it exercises the same
 * Dmn_DiscoveryClient and bootstrap helpers that library consumers use, with
 * no DMesgNet, Kafka, or GUI involvement.
 *
 * TXT data printed or accepted here is untrusted peer input; the tool
 * validates format only. Discovery is not authentication, and a discovered
 * endpoint is not proof of reachability.
 *
 * Exit status: 0 success, 1 runtime failure, 2 usage error, 3 resolve found
 * no matching candidate or no TXT value before the deadline, 4 advertise
 * name collision.
 */

#include "dmn-discover-cli.hpp"

#include "dmn-discovery-bootstrap.hpp"
#include "dmn-discovery.hpp"
#include "dmn-runtime.hpp"

#include <chrono>
#include <cstdint>
#include <iostream>
#include <string>
#include <string_view>
#include <syncstream>
#include <thread>
#include <vector>

namespace {

using namespace dmn;
using namespace std::chrono_literals;

constexpr int kExitFailure{1};
constexpr int kExitUsage{2};
constexpr int kExitNotFound{3};
constexpr int kExitCollision{4};
constexpr auto kStatusPoll{20ms};

void printError(std::string_view operation, const Dmn_DiscoveryError &error) {
  std::osyncstream{std::cerr} << "dmn-discover: " << operation
                              << " failed: " << error.detail << '\n';
}

int runBrowse(const Dmn_DiscoverCliOptions &options) {
  auto client{Dmn_DiscoveryClient::create()};
  if (!client) {
    printError("create discovery client", client.error());

    return kExitFailure;
  }

  Dmn_DiscoveryQuery query{};
  query.service_type = options.service_type;
  query.domain = options.domain;
  query.interface_index = options.interface_index;
  query.address_families = {Dmn_DiscoveryAddressFamily::IPv4,
                            Dmn_DiscoveryAddressFamily::IPv6};
  auto browser{
      (*client)->browse(std::move(query), [](Dmn_DiscoveryEvent event) {
        if ((event.kind == Dmn_DiscoveryEventKind::Added ||
             event.kind == Dmn_DiscoveryEventKind::Changed) &&
            event.candidate) {
          std::osyncstream{std::cout}
              << formatDiscoveryCandidateLine(*event.candidate) << '\n';
        }
      })};
  if (!browser) {
    printError("browse", browser.error());
    static_cast<void>((*client)->shutdown());

    return kExitFailure;
  }

  const auto deadline{std::chrono::steady_clock::now() + options.timeout};
  while (std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(kStatusPoll);
  }

  static_cast<void>((*browser)->stop());
  static_cast<void>((*client)->shutdown());

  return 0;
}

int runResolve(const Dmn_DiscoverCliOptions &options) {
  Dmn_DiscoveryBootstrapRequest request{};
  request.service_type = options.service_type;
  request.domain = options.domain;
  request.txt_key = options.txt_key;
  request.timeout = options.timeout;
  request.interface_index = options.interface_index;
  request.address_families = {Dmn_DiscoveryAddressFamily::IPv4,
                              Dmn_DiscoveryAddressFamily::IPv6};

  const auto result{resolveFirstDiscoveryBootstrap(request)};
  if (!result) {
    printError("resolve", result.error());

    return result.error().kind == Dmn_DiscoveryErrorKind::Resolution
               ? kExitNotFound
               : kExitFailure;
  }

  if (!options.txt_key.empty()) {
    if (!result->value) {
      std::osyncstream{std::cerr} << "dmn-discover: candidate has no TXT key '"
                                  << options.txt_key << "'\n";

      return kExitNotFound;
    }

    std::osyncstream{std::cout} << *result->value << '\n';

    return 0;
  }

  std::osyncstream{std::cout} << result->candidate.srv->target << ":"
                              << result->candidate.srv->port << '\n';

  return 0;
}

int runAdvertise(const Dmn_DiscoverCliOptions &options) {
  std::vector<Dmn_DiscoveryTxtEntry> txt{};
  for (const auto &[key, value] : options.txt) {
    auto entry{encodeDiscoveryTxtEntry(key, value)};
    if (!entry) {
      printError("encode TXT", entry.error());

      return kExitUsage;
    }

    txt.push_back(std::move(*entry));
  }

  if (auto valid{validateDiscoveryTxtEntries(txt)}; !valid) {
    printError("validate TXT", valid.error());

    return kExitUsage;
  }

  auto runtime{Dmn_Runtime_Manager<>::createInstance()};
  auto client{Dmn_DiscoveryClient::create()};
  if (!client) {
    printError("create discovery client", client.error());

    return kExitFailure;
  }

  auto registration{(*client)->advertise(
      {{options.instance, options.service_type, options.domain, {}},
       options.port,
       std::move(txt)},
      [](Dmn_DiscoveryRegistrationStatus) {})};
  if (!registration) {
    printError("advertise", registration.error());
    static_cast<void>((*client)->shutdown());

    return kExitFailure;
  }

  bool established{false};
  const auto deadline{std::chrono::steady_clock::now() + options.timeout};
  while (!established && std::chrono::steady_clock::now() < deadline) {
    const auto status{(*registration)->status()};
    if (!status) {
      printError("registration status", status.error());
      static_cast<void>((*registration)->stop());
      static_cast<void>((*client)->shutdown());

      return kExitFailure;
    }

    if (status->state == Dmn_DiscoveryRegistrationState::Collision) {
      std::osyncstream{std::cerr}
          << "dmn-discover: instance name collides with another advertiser\n";
      static_cast<void>((*registration)->stop());
      static_cast<void>((*client)->shutdown());

      return kExitCollision;
    }

    if (status->state == Dmn_DiscoveryRegistrationState::Failed ||
        status->state == Dmn_DiscoveryRegistrationState::Overflow) {
      std::osyncstream{std::cerr}
          << "dmn-discover: registration failed"
          << (status->error ? ": " + status->error->detail : "") << '\n';
      static_cast<void>((*registration)->stop());
      static_cast<void>((*client)->shutdown());

      return kExitFailure;
    }

    if (status->state == Dmn_DiscoveryRegistrationState::Established) {
      established = true;
    }

    std::this_thread::sleep_for(kStatusPoll);
  }

  if (!established) {
    std::osyncstream{std::cerr}
        << "dmn-discover: registration did not establish before the deadline\n";
    static_cast<void>((*registration)->stop());
    static_cast<void>((*client)->shutdown());

    return kExitFailure;
  }

  std::osyncstream{std::cout} << "established " << options.instance << " "
                              << options.service_type << " " << options.port
                              << '\n';

  // The file is fully buffered when stdout is redirected; flush so supervisors
  // and tests can observe readiness before the process exits.
  std::cout.flush();

  // Blocks until the runtime's default SIGINT/SIGTERM handlers exit the loop;
  // the registration is then withdrawn before the process exits.
  runtime->enterMainLoop();
  static_cast<void>((*registration)->stop());
  static_cast<void>((*client)->shutdown());

  return 0;
}

} // namespace

int main(int argc, char *argv[]) {
  auto options{dmn::parseDiscoverCliArguments(argc, argv)};
  if (!options) {
    std::cerr << "dmn-discover: " << options.error() << '\n'
              << dmn::discoverCliUsage();

    return kExitUsage;
  }

  switch (options->command) {
  case dmn::Dmn_DiscoverCliCommand::kVersion:
    std::cout << "dmn-discover " << DMN_VERSION << '\n';

    return 0;
  case dmn::Dmn_DiscoverCliCommand::kBrowse:
    return runBrowse(*options);
  case dmn::Dmn_DiscoverCliCommand::kResolve:
    return runResolve(*options);
  case dmn::Dmn_DiscoverCliCommand::kAdvertise:
    return runAdvertise(*options);
  case dmn::Dmn_DiscoverCliCommand::kHelp:
    break;
  }

  std::cout << dmn::discoverCliUsage();

  return 0;
}
