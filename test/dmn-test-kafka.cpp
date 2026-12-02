/**
 * Copyright © 2025 - 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-test-kafka.cpp
 * @brief Test Dmn_Kafka producer and consumer message exchange.
 */

#include "dmn-kafka-test-common.hpp"

#include <cstdlib>

TEST(DmnKafkaIntegration, ExchangesMessagesAndTimesOutWhenIdle) {
  const auto *configured{std::getenv("DMN_TEST_KAFKA_BOOTSTRAP")};
  dmn::test::runKafkaExchange(configured ? configured : "localhost:9092");
}
