/**
 * Copyright © 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-test-discover-cli.cpp
 * @brief Deterministic tests for dmn-discover argument parsing and output
 * formatting.
 */

#include "../src/app/dmn-discover-cli.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <string>
#include <vector>

namespace {

using namespace std::chrono_literals;

template <std::size_t N> auto parse(const char *const (&args)[N]) {
  return dmn::parseDiscoverCliArguments(static_cast<int>(N), args);
}

dmn::Dmn_DiscoveryCandidate candidate() {
  dmn::Dmn_DiscoveryCandidate result{};
  result.key.instance = "agent one";
  result.key.service_type = "_dmnkafka._tcp";
  result.key.domain = "local.";
  result.hostname = "agent.local.";
  result.srv = dmn::Dmn_DiscoverySrvRecord{0, 0, 9092, "agent.local."};
  result.addresses = {
      {dmn::Dmn_DiscoveryAddressFamily::IPv4, {192, 0, 2, 10}, {}}};
  result.txt_state = dmn::Dmn_DiscoveryTxtState::Present;
  const std::string text{"bootstrap=127.0.0.1:9092"};
  result.txt = {{text.begin(), text.end()}};

  return result;
}

} // namespace

TEST(DmnDiscoverCliTest, ParsesVersionAndRejectsMissingSubcommand) {
  const char *const version[]{"dmn-discover", "--version"};
  auto parsed{parse(version)};
  ASSERT_TRUE(parsed);
  EXPECT_EQ(parsed->command, dmn::Dmn_DiscoverCliCommand::kVersion);

  const char *const none[]{"dmn-discover"};
  EXPECT_FALSE(parse(none));

  const char *const unknown[]{"dmn-discover", "fly"};
  EXPECT_FALSE(parse(unknown));
}

TEST(DmnDiscoverCliTest, ParsesBrowseWithCommonOptions) {
  const char *const args[]{"dmn-discover", "browse",      "_dmnecho._udp",
                           "--domain",     "local.",      "--timeout",
                           "1500",         "--interface", "3"};
  auto parsed{parse(args)};
  ASSERT_TRUE(parsed) << parsed.error();
  EXPECT_EQ(parsed->command, dmn::Dmn_DiscoverCliCommand::kBrowse);
  EXPECT_EQ(parsed->service_type, "_dmnecho._udp");
  EXPECT_EQ(parsed->domain, "local.");
  EXPECT_EQ(parsed->timeout, 1500ms);
  ASSERT_TRUE(parsed->interface_index);
  EXPECT_EQ(*parsed->interface_index, 3U);
}

TEST(DmnDiscoverCliTest, BrowseAppliesDefaultsAndRejectsBadOptions) {
  const char *const minimal[]{"dmn-discover", "browse", "_dmnecho._udp"};
  auto parsed{parse(minimal)};
  ASSERT_TRUE(parsed) << parsed.error();
  EXPECT_EQ(parsed->timeout, 5000ms);
  EXPECT_EQ(parsed->domain, "local.");
  EXPECT_FALSE(parsed->interface_index);

  const char *const missingType[]{"dmn-discover", "browse"};
  EXPECT_FALSE(parse(missingType));

  const char *const unknownOption[]{"dmn-discover", "browse", "_t._tcp",
                                    "--frob"};
  EXPECT_FALSE(parse(unknownOption));

  const char *const missingValue[]{"dmn-discover", "browse", "_t._tcp",
                                   "--timeout"};
  EXPECT_FALSE(parse(missingValue));

  const char *const badNumber[]{"dmn-discover", "browse", "_t._tcp",
                                "--timeout", "soon"};
  EXPECT_FALSE(parse(badNumber));

  const char *const zeroTimeout[]{"dmn-discover", "browse", "_t._tcp",
                                  "--timeout", "0"};
  EXPECT_FALSE(parse(zeroTimeout));
}

TEST(DmnDiscoverCliTest, ParsesResolveWithOptionalTxtKey) {
  const char *const withKey[]{"dmn-discover", "resolve", "_dmnkafka._tcp",
                              "--txt-key", "bootstrap"};
  auto parsed{parse(withKey)};
  ASSERT_TRUE(parsed) << parsed.error();
  EXPECT_EQ(parsed->command, dmn::Dmn_DiscoverCliCommand::kResolve);
  EXPECT_EQ(parsed->txt_key, "bootstrap");

  const char *const noKey[]{"dmn-discover", "resolve", "_dmnkafka._tcp"};
  auto without{parse(noKey)};
  ASSERT_TRUE(without) << without.error();
  EXPECT_TRUE(without->txt_key.empty());

  const char *const missingValue[]{"dmn-discover", "resolve", "_t._tcp",
                                   "--txt-key"};
  EXPECT_FALSE(parse(missingValue));
}

TEST(DmnDiscoverCliTest, ParsesAdvertiseWithTxtPairs) {
  const char *const args[]{"dmn-discover",
                           "advertise",
                           "agent one",
                           "_dmnkafka._tcp",
                           "9092",
                           "--txt",
                           "bootstrap=127.0.0.1:9092",
                           "--txt",
                           "version=1",
                           "--domain",
                           "local."};
  auto parsed{parse(args)};
  ASSERT_TRUE(parsed) << parsed.error();
  EXPECT_EQ(parsed->command, dmn::Dmn_DiscoverCliCommand::kAdvertise);
  EXPECT_EQ(parsed->instance, "agent one");
  EXPECT_EQ(parsed->service_type, "_dmnkafka._tcp");
  EXPECT_EQ(parsed->port, 9092);
  ASSERT_EQ(parsed->txt.size(), 2U);
  EXPECT_EQ(parsed->txt[0].first, "bootstrap");
  EXPECT_EQ(parsed->txt[0].second, "127.0.0.1:9092");
  EXPECT_EQ(parsed->txt[1].first, "version");
}

TEST(DmnDiscoverCliTest, AdvertiseRejectsMalformedArguments) {
  const char *const missingArgs[]{"dmn-discover", "advertise", "agent",
                                  "_t._tcp"};
  EXPECT_FALSE(parse(missingArgs));

  const char *const badPort[]{"dmn-discover", "advertise", "agent", "_t._tcp",
                              "http"};
  EXPECT_FALSE(parse(badPort));

  const char *const zeroPort[]{"dmn-discover", "advertise", "agent", "_t._tcp",
                               "0"};
  EXPECT_FALSE(parse(zeroPort));

  const char *const highPort[]{"dmn-discover", "advertise", "agent", "_t._tcp",
                               "65536"};
  EXPECT_FALSE(parse(highPort));

  const char *const bareTxt[]{"dmn-discover", "advertise", "agent",   "_t._tcp",
                              "80",           "--txt",     "noequals"};
  EXPECT_FALSE(parse(bareTxt));

  const char *const unknownOption[]{
      "dmn-discover", "advertise", "agent", "_t._tcp", "80", "--timeout", "5"};
  EXPECT_FALSE(parse(unknownOption));
}

TEST(DmnDiscoverCliTest, EscapesNonPrintableTxtBytes) {
  const dmn::Dmn_DiscoveryTxtEntry plain{'k', '=', 'v'};
  EXPECT_EQ(dmn::escapeDiscoveryTxt(plain), "k=v");

  const dmn::Dmn_DiscoveryTxtEntry binary{'k', '=', 0x00, 0xff, '\\', 'z'};
  EXPECT_EQ(dmn::escapeDiscoveryTxt(binary), "k=\\x00\\xff\\x5cz");
}

TEST(DmnDiscoverCliTest, FormatsCandidateLine) {
  EXPECT_EQ(dmn::formatDiscoveryCandidateLine(candidate()),
            "agent one | _dmnkafka._tcp | local. | agent.local. | 9092 | "
            "192.0.2.10 | bootstrap=127.0.0.1:9092");
}

TEST(DmnDiscoverCliTest, FormatsUnknownFieldsAsDash) {
  dmn::Dmn_DiscoveryCandidate empty{};
  empty.key.instance = "inst";
  empty.key.service_type = "_t._tcp";
  empty.key.domain = "local.";

  EXPECT_EQ(dmn::formatDiscoveryCandidateLine(empty),
            "inst | _t._tcp | local. | - | - | - | -");
}

TEST(DmnDiscoverCliTest, UsageMentionsAllSubcommands) {
  const auto usage{dmn::discoverCliUsage()};
  EXPECT_NE(usage.find("browse"), std::string::npos);
  EXPECT_NE(usage.find("resolve"), std::string::npos);
  EXPECT_NE(usage.find("advertise"), std::string::npos);
  EXPECT_NE(usage.find("--version"), std::string::npos);
}
