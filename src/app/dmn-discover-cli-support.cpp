/**
 * Copyright © 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-discover-cli-support.cpp
 * @brief Implementation of the dmn-discover parsing and formatting helpers
 * declared in dmn-discover-cli.hpp.
 */

#include "dmn-discover-cli.hpp"

#include <charconv>
#include <string_view>

namespace dmn {

namespace {

constexpr std::string_view kCommonOptions[]{"--domain", "--timeout",
                                            "--interface"};

[[nodiscard]] std::expected<std::uint32_t, std::string>
parseUnsigned(std::string_view text, std::string_view option) {
  std::uint32_t value{};
  const auto *first{text.data()};
  const auto *last{text.data() + text.size()};
  const auto parsed{std::from_chars(first, last, value)};
  if (text.empty() || parsed.ec != std::errc{} || parsed.ptr != last) {
    return std::unexpected{std::string{option} + " expects a number, got '" +
                           std::string{text} + "'"};
  }

  return value;
}

[[nodiscard]] std::expected<bool, std::string>
applyCommonOption(Dmn_DiscoverCliOptions &options, std::string_view name,
                  std::string_view value) {
  if (name == "--domain") {
    if (value.empty()) {
      return std::unexpected{std::string{"--domain expects a DNS domain"}};
    }

    options.domain = value;

    return true;
  }

  if (name == "--timeout") {
    auto parsed{parseUnsigned(value, name)};
    if (!parsed) {
      return std::unexpected{std::move(parsed).error()};
    }

    if (*parsed == 0) {
      return std::unexpected{std::string{"--timeout must be positive"}};
    }

    options.timeout = std::chrono::milliseconds{*parsed};

    return true;
  }

  if (name == "--interface") {
    auto parsed{parseUnsigned(value, name)};
    if (!parsed) {
      return std::unexpected{std::move(parsed).error()};
    }

    options.interface_index = *parsed;

    return true;
  }

  return false;
}

[[nodiscard]] std::string formatAddress(const Dmn_DiscoveryAddress &address) {
  constexpr char kHex[]{"0123456789abcdef"};
  std::string result{};
  if (address.family == Dmn_DiscoveryAddressFamily::IPv4 &&
      address.bytes.size() == 4) {
    for (std::size_t i{0}; i < 4; ++i) {
      if (i > 0) {
        result.push_back('.');
      }

      result += std::to_string(address.bytes[i]);
    }

    return result;
  }

  if (address.family == Dmn_DiscoveryAddressFamily::IPv6 &&
      address.bytes.size() == 16) {
    for (std::size_t group{0}; group < 8; ++group) {
      if (group > 0) {
        result.push_back(':');
      }

      const auto high{address.bytes[group * 2]};
      const auto low{address.bytes[group * 2 + 1]};
      result.push_back(kHex[(high >> 4U) & 0xfU]);
      result.push_back(kHex[high & 0xfU]);
      result.push_back(kHex[(low >> 4U) & 0xfU]);
      result.push_back(kHex[low & 0xfU]);
    }

    return result;
  }

  return {};
}

} // namespace

std::expected<Dmn_DiscoverCliOptions, std::string>
parseDiscoverCliArguments(int argc, const char *const argv[]) try {
  Dmn_DiscoverCliOptions options{};
  if (argc == 2 && std::string_view{argv[1]} == "--version") {
    options.command = Dmn_DiscoverCliCommand::kVersion;

    return options;
  }

  if (argc < 2) {
    return std::unexpected{std::string{"missing subcommand"}};
  }

  const std::string_view subcommand{argv[1]};
  int index{2};
  if (subcommand == "browse" || subcommand == "resolve") {
    options.command = subcommand == "browse" ? Dmn_DiscoverCliCommand::kBrowse
                                             : Dmn_DiscoverCliCommand::kResolve;
    if (argc < 3) {
      return std::unexpected{std::string{subcommand} +
                             " expects a service type"};
    }

    options.service_type = argv[2];
    index = 3;
    while (index < argc) {
      const std::string_view name{argv[index]};
      if (options.command == Dmn_DiscoverCliCommand::kResolve &&
          name == "--txt-key") {
        if (++index >= argc) {
          return std::unexpected{std::string{"--txt-key expects a value"}};
        }

        options.txt_key = argv[index++];
        continue;
      }

      bool matched{false};
      for (const auto spec : kCommonOptions) {
        if (name != spec) {
          continue;
        }

        if (++index >= argc) {
          return std::unexpected{std::string{name} + " expects a value"};
        }

        auto applied{applyCommonOption(options, name, argv[index++])};
        if (!applied) {
          return std::unexpected{std::move(applied).error()};
        }

        matched = true;
        break;
      }

      if (!matched) {
        return std::unexpected{"unknown option: " + std::string{name}};
      }
    }

    if (options.service_type.empty()) {
      return std::unexpected{std::string{"empty service type"}};
    }

    return options;
  }

  if (subcommand == "advertise") {
    options.command = Dmn_DiscoverCliCommand::kAdvertise;
    if (argc < 5) {
      return std::unexpected{
          std::string{"advertise expects an instance, service type and port"}};
    }

    options.instance = argv[2];
    options.service_type = argv[3];
    auto port{parseUnsigned(argv[4], "port")};
    if (!port) {
      return std::unexpected{std::move(port).error()};
    }

    if (*port == 0 || *port > 65535) {
      return std::unexpected{std::string{"port must be in 1-65535"}};
    }

    options.port = static_cast<std::uint16_t>(*port);
    index = 5;
    while (index < argc) {
      const std::string_view name{argv[index]};
      if (name == "--txt") {
        if (++index >= argc) {
          return std::unexpected{std::string{"--txt expects a key=value"}};
        }

        const std::string_view pair{argv[index++]};
        const auto equals{pair.find('=')};
        if (equals == std::string_view::npos) {
          return std::unexpected{std::string{"--txt expects key=value, got '"} +
                                 std::string{pair} + "'"};
        }

        options.txt.emplace_back(pair.substr(0, equals),
                                 pair.substr(equals + 1));
        continue;
      }

      if (name == "--domain") {
        if (++index >= argc) {
          return std::unexpected{std::string{"--domain expects a value"}};
        }

        options.domain = argv[index++];
        continue;
      }

      return std::unexpected{"unknown option: " + std::string{name}};
    }

    if (options.instance.empty() || options.service_type.empty()) {
      return std::unexpected{std::string{"empty instance or service type"}};
    }

    return options;
  }

  return std::unexpected{"unknown subcommand: " + std::string{subcommand}};
} catch (const std::bad_alloc &) {
  return std::unexpected{std::string{"out of memory"}};
}

std::string escapeDiscoveryTxt(const Dmn_DiscoveryTxtEntry &entry) {
  constexpr char kHex[]{"0123456789abcdef"};
  std::string result{};
  result.reserve(entry.size());
  for (const auto raw : entry) {
    if (raw >= 0x20 && raw <= 0x7e && raw != '\\') {
      result.push_back(static_cast<char>(raw));
      continue;
    }

    result += "\\x";
    result.push_back(kHex[(raw >> 4U) & 0xfU]);
    result.push_back(kHex[raw & 0xfU]);
  }

  return result;
}

std::string
formatDiscoveryCandidateLine(const Dmn_DiscoveryCandidate &candidate) {
  std::string line{candidate.key.instance};
  line += " | " + candidate.key.service_type;
  line += " | " + candidate.key.domain;
  line += " | ";
  line += candidate.hostname.empty() ? "-" : candidate.hostname;
  line += " | ";
  line += candidate.srv ? std::to_string(candidate.srv->port) : "-";
  line += " | ";

  std::string addresses{};
  for (const auto &address : candidate.addresses) {
    const auto formatted{formatAddress(address)};
    if (formatted.empty()) {
      continue;
    }

    if (!addresses.empty()) {
      addresses += ",";
    }

    addresses += formatted;
  }

  line += addresses.empty() ? "-" : addresses;
  line += " | ";
  if (candidate.txt_state != Dmn_DiscoveryTxtState::Present ||
      candidate.txt.empty()) {
    line += "-";
  } else {
    bool first{true};
    for (const auto &entry : candidate.txt) {
      if (!first) {
        line.push_back(' ');
      }

      first = false;
      line += escapeDiscoveryTxt(entry);
    }
  }

  return line;
}

std::string discoverCliUsage() {
  return std::string{
      "usage:\n"
      "  dmn-discover browse <service-type> [--domain D] [--timeout MS] "
      "[--interface N]\n"
      "  dmn-discover resolve <service-type> [--txt-key K] [--domain D] "
      "[--timeout MS] [--interface N]\n"
      "  dmn-discover advertise <instance> <service-type> <port> [--txt "
      "K=V]... "
      "[--domain D]\n"
      "  dmn-discover --version\n"};
}

} // namespace dmn
