/**
 * Copyright © 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-test-kafka-discovery.cpp
 * @brief Discover a local agent's Kafka bootstrap address in TXT metadata.
 */

#include "dmn-discovery.hpp"
#include "dmn-kafka-test-common.hpp"

#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
constexpr std::string_view kServiceType{"_dmnkafka._tcp"};
constexpr std::string_view kBootstrap{"127.0.0.1:9092"};
constexpr std::uint16_t kAgentPort{9};

std::optional<std::string>
bootstrapFromTxt(const dmn::Dmn_DiscoveryCandidate &candidate) {
  if (candidate.txt_state != dmn::Dmn_DiscoveryTxtState::Present) {
    return {};
  }

  constexpr std::string_view prefix{"bootstrap="};
  std::optional<std::string> result;
  for (const auto &entry : candidate.txt) {
    const std::string value{entry.begin(), entry.end()};
    if (value.starts_with(prefix)) {
      if (result || value.size() == prefix.size()) {
        return {};
      }

      result = value.substr(prefix.size());
    }
  }

  return result;
}

TEST(DmnKafkaDiscoveryIntegration, ConnectsUsingTxtBootstrapNotAgentSrv) {
  const std::string instance{"dmn-kafka-agent-" + std::to_string(getpid())};
  auto agentResult{dmn::Dmn_DiscoveryClient::create()};
  ASSERT_TRUE(agentResult) << agentResult.error().detail;
  auto agent{std::move(*agentResult)};
  const std::string txt{"bootstrap=" + std::string{kBootstrap}};
  dmn::Dmn_DiscoveryTxtEntry entry{txt.begin(), txt.end()};
  auto registrationResult{
      agent->advertise({{instance, std::string{kServiceType}, "local.", {}},
                        kAgentPort,
                        {std::move(entry)}},
                       [](dmn::Dmn_DiscoveryRegistrationStatus) {})};
  ASSERT_TRUE(registrationResult) << registrationResult.error().detail;
  auto registration{std::move(*registrationResult)};

  auto clientResult{dmn::Dmn_DiscoveryClient::create()};
  ASSERT_TRUE(clientResult) << clientResult.error().detail;
  auto client{std::move(*clientResult)};
  dmn::Dmn_DiscoveryQuery query;
  query.service_type = kServiceType;
  query.address_families = {dmn::Dmn_DiscoveryAddressFamily::IPv4};
  auto browserResult{
      client->browse(std::move(query), [](dmn::Dmn_DiscoveryEvent) {})};
  ASSERT_TRUE(browserResult) << browserResult.error().detail;
  auto browser{std::move(*browserResult)};

  std::optional<std::string> discovered;
  const auto deadline{std::chrono::steady_clock::now() + 20s};
  while (!discovered && std::chrono::steady_clock::now() < deadline) {
    const auto status{registration->status()};
    ASSERT_TRUE(status) << status.error().detail;
    ASSERT_NE(status->state, dmn::Dmn_DiscoveryRegistrationState::Collision);
    ASSERT_NE(status->state, dmn::Dmn_DiscoveryRegistrationState::Failed);
    ASSERT_NE(status->state, dmn::Dmn_DiscoveryRegistrationState::Overflow);
    const auto snapshot{browser->snapshot()};
    ASSERT_TRUE(snapshot) << snapshot.error().detail;
    for (const auto &candidate : snapshot->candidates) {
      if (candidate.key.instance == instance && candidate.srv &&
          candidate.srv->port == kAgentPort) {
        discovered = bootstrapFromTxt(candidate);
      }
    }

    if (!discovered) {
      std::this_thread::sleep_for(20ms);
    }
  }

  ASSERT_TRUE(discovered) << "Kafka agent TXT discovery timed out";
  ASSERT_EQ(*discovered, kBootstrap);
  dmn::test::runKafkaExchange(*discovered);
  EXPECT_TRUE(browser->stop());
  EXPECT_TRUE(client->shutdown());
  EXPECT_TRUE(registration->stop());
  EXPECT_TRUE(agent->shutdown());
}

} // namespace
