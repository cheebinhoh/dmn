/**
 * Copyright © 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-kafka-test-common.hpp
 * @brief Shared Kafka integration exchange for direct and discovered brokers.
 */

#ifndef DMN_KAFKA_TEST_COMMON_HPP_
#define DMN_KAFKA_TEST_COMMON_HPP_

#include "kafka/dmn-kafka.hpp"

#include <gtest/gtest.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <string>

namespace dmn::test {

inline void runKafkaExchange(const std::string &bootstrap) {
  using namespace std::chrono_literals;
  const auto id{
      std::to_string(getpid()) + "-" +
      std::to_string(
          std::chrono::steady_clock::now().time_since_epoch().count())};
  const std::string group{"dmn-kafka-test-" + id};
  const std::string prefix{"dmn-kafka-test-" + id + ":"};
  const std::array<std::string, 2> messages{prefix + "heartbeat : test 1",
                                            prefix + "heartbeat : test 2"};

  Dmn_Kafka::ConfigType writer{{"bootstrap.servers", bootstrap},
                               {"acks", "all"},
                               {"message.timeout.ms", "20000"},
                               {Dmn_Kafka::Topic, "timer_counter"},
                               {Dmn_Kafka::Key, "tick"}};
  Dmn_Kafka::ConfigType reader{{"bootstrap.servers", bootstrap},
                               {"group.id", group},
                               {"auto.offset.reset", "earliest"},
                               {Dmn_Kafka::Topic, "timer_counter"},
                               {Dmn_Kafka::PollTimeoutMs, "1000"}};

  {
    Dmn_Kafka producer{Dmn_Kafka::Role::kProducer, writer};
    Dmn_Kafka consumer{Dmn_Kafka::Role::kConsumer, reader};
    for (const auto &message : messages) {
      producer.write(message);
    }

    std::size_t received{0};
    const auto deadline{std::chrono::steady_clock::now() + 30s};
    while (received < messages.size() &&
           std::chrono::steady_clock::now() < deadline) {
      auto message{consumer.read()};
      if (message && message->starts_with(prefix)) {
        ASSERT_EQ(*message, messages[received]);
        ++received;
      }
    }

    ASSERT_EQ(received, messages.size()) << "Kafka message exchange timed out";
  }

  reader[Dmn_Kafka::PollTimeoutMs] = "7000";
  Dmn_Kafka consumer{Dmn_Kafka::Role::kConsumer, reader};
  const auto started{std::chrono::steady_clock::now()};
  const auto message{consumer.read()};
  const auto elapsed{std::chrono::steady_clock::now() - started};
  EXPECT_FALSE(message.has_value());
  EXPECT_GE(elapsed, 5s);
}

} // namespace dmn::test

#endif // DMN_KAFKA_TEST_COMMON_HPP_
