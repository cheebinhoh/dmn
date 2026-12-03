/**
 * Copyright © 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-discover-cli.hpp
 * @brief Argument parsing and output formatting for the dmn-discover CLI.
 *
 * These helpers are internal to the dmn-discover application and its unit
 * tests; they are not installed and are not part of the public library API.
 * Keeping them free of process I/O lets the parsing matrix and output format
 * be tested deterministically without a discovery daemon.
 */

#ifndef DMN_DISCOVER_CLI_HPP_
#define DMN_DISCOVER_CLI_HPP_

#include "dmn-discovery.hpp"

#include <chrono>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace dmn {

/**
 * @brief dmn-discover subcommand selected by the command line.
 */
enum class Dmn_DiscoverCliCommand {
  kBrowse,
  kResolve,
  kAdvertise,
  kVersion,
  kHelp
};

/**
 * @brief Parsed dmn-discover command line.
 */
struct Dmn_DiscoverCliOptions {
  /**
   * @brief Selected subcommand.
   */
  Dmn_DiscoverCliCommand command{Dmn_DiscoverCliCommand::kHelp};

  /**
   * @brief DNS-SD service type argument, such as `_dmnecho._udp`.
   */
  std::string service_type;

  /**
   * @brief Instance label for advertise; empty for browse and resolve.
   */
  std::string instance;

  /**
   * @brief DNS domain; defaults to `local.`.
   */
  std::string domain{"local."};

  /**
   * @brief Browse/resolve deadline or advertise establishment deadline.
   */
  std::chrono::milliseconds timeout{5000};

  /**
   * @brief Selected interface index, or empty for all interfaces.
   */
  std::optional<std::uint32_t> interface_index;

  /**
   * @brief TXT key extracted by resolve; empty prints the SRV endpoint.
   */
  std::string txt_key;

  /**
   * @brief Service port for advertise, in host byte order.
   */
  std::uint16_t port{};

  /**
   * @brief Ordered `key=value` pairs for advertise.
   */
  std::vector<std::pair<std::string, std::string>> txt;
};

/**
 * @brief Parse a dmn-discover command line.
 *
 * @param argc Process argument count.
 * @param argv Process arguments, including the program name.
 * @return The parsed options, or a usage error message. `kHelp` and
 *         `kVersion` are successful parse results, not errors.
 */
[[nodiscard]] std::expected<Dmn_DiscoverCliOptions, std::string>
parseDiscoverCliArguments(int argc, const char *const argv[]);

/**
 * @brief Render TXT entry bytes as `key=value` text.
 *
 * Printable ASCII except `\\` is copied verbatim; every other byte is
 * escaped as `\xNN` with lowercase hexadecimal digits.
 *
 * @param entry Opaque TXT entry bytes.
 * @return Escaped, printable rendering.
 */
[[nodiscard]] std::string
escapeDiscoveryTxt(const Dmn_DiscoveryTxtEntry &entry);

/**
 * @brief Format one candidate as a single browse output line.
 *
 * The layout is
 * `INSTANCE | TYPE | DOMAIN | HOST | PORT | ADDRESSES | TXT`, where unknown
 * fields render as `-`, addresses are comma-joined, and TXT entries are
 * space-joined escaped `key=value` strings.
 *
 * @param candidate Candidate to render.
 * @return One output line without a trailing newline.
 */
[[nodiscard]] std::string
formatDiscoveryCandidateLine(const Dmn_DiscoveryCandidate &candidate);

/**
 * @brief Print the dmn-discover usage text.
 *
 * @return Usage text ending with a newline.
 */
[[nodiscard]] std::string discoverCliUsage();

} // namespace dmn

#endif // DMN_DISCOVER_CLI_HPP_
