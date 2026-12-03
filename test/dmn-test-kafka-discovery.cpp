/**
 * Copyright © 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-test-kafka-discovery.cpp
 * @brief Discover a local agent's Kafka bootstrap address in TXT metadata.
 */

#include "dmn-discovery-bootstrap.hpp"
#include "dmn-discovery.hpp"
#include "dmn-kafka-test-common.hpp"

#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>

namespace {

using namespace std::chrono_literals;
constexpr std::string_view kServiceType{"_dmnkafka._tcp"};
constexpr std::string_view kBootstrap{"127.0.0.1:9092"};
constexpr std::uint16_t kAgentPort{9};

TEST(DmnKafkaDiscoveryIntegration, ConnectsUsingTxtBootstrapNotAgentSrv) {
  const std::string instance{"dmn-kafka-agent-" + std::to_string(getpid())};
  auto agentResult{dmn::Dmn_DiscoveryClient::create()};
  ASSERT_TRUE(agentResult) << agentResult.error().detail;
  auto agent{std::move(*agentResult)};
  auto entry{dmn::encodeDiscoveryTxtEntry("bootstrap", kBootstrap)};
  ASSERT_TRUE(entry) << entry.error().detail;
  auto registrationResult{
      agent->advertise({{instance, std::string{kServiceType}, "local.", {}},
                        kAgentPort,
                        {std::move(*entry)}},
                       [](dmn::Dmn_DiscoveryRegistrationStatus) {})};
  ASSERT_TRUE(registrationResult) << registrationResult.error().detail;
  auto registration{std::move(*registrationResult)};

  auto clientResult{dmn::Dmn_DiscoveryClient::create()};
  ASSERT_TRUE(clientResult) << clientResult.error().detail;
  auto client{std::move(*clientResult)};

  dmn::Dmn_DiscoveryBootstrapRequest request{};
  request.service_type = kServiceType;
  request.instance = instance;
  request.txt_key = "bootstrap";
  request.timeout = 20s;
  const auto discovered{dmn::resolveFirstDiscoveryBootstrap(*client, request)};
  ASSERT_TRUE(discovered) << discovered.error().detail;
  ASSERT_TRUE(discovered->value);

  const auto status{registration->status()};
  ASSERT_TRUE(status) << status.error().detail;
  ASSERT_NE(status->state, dmn::Dmn_DiscoveryRegistrationState::Collision);
  ASSERT_NE(status->state, dmn::Dmn_DiscoveryRegistrationState::Failed);
  ASSERT_NE(status->state, dmn::Dmn_DiscoveryRegistrationState::Overflow);
  ASSERT_TRUE(discovered->candidate.srv);
  ASSERT_EQ(discovered->candidate.srv->port, kAgentPort);

  ASSERT_EQ(*discovered->value, kBootstrap);
  dmn::test::runKafkaExchange(*discovered->value);
  EXPECT_TRUE(client->shutdown());
  EXPECT_TRUE(registration->stop());
  EXPECT_TRUE(agent->shutdown());
}

} // namespace
