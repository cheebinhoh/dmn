/**
 * Copyright © 2025 - 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-test-dmesgnet-with-kafka-4.cpp
 * @brief Unit test for two Dmn_DMesgNet_Kafka instances joining a distributed
 * messaging network via Kafka.
 *
 * This test asserts that two Dmn_DMesgNet_Kafka objects can join a distributed
 * messaging network over Confluent Cloud using Dmn_Kafka I/O and librdkafka.
 *
 * Each object's system-state node list should include the other object's
 * identifier as a neighbor.
 */

#include <gtest/gtest.h>

#include <chrono>
#include <iostream>
#include <map>
#include <string>
#include <thread>

#include "kafka/dmn-dmesgnet-kafka.hpp"

#include "kafka/dmn-kafka.hpp"

#include "proto/dmn-dmesg.pb.h"

int main(int argc, char *argv[]) {
  ::testing::InitGoogleTest(&argc, argv);

  {
    // Use a unique topic per run: stale sys messages from other test runs
    // sharing the broker carry earlier initialized timestamps and would win
    // the master-election seniority comparison against live nodes.
    const std::string kafka_topic{
        "Dmn_dmesgnet_" +
        std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count())};

    // reader
    dmn::Dmn_Kafka::ConfigType read_configs_other{};
    read_configs_other["bootstrap.servers"] = "localhost:9092";
    read_configs_other["group.id"] = "dmesg_other";
    read_configs_other["auto.offset.reset"] = "earliest";
    read_configs_other[dmn::Dmn_Kafka::Topic] = kafka_topic;
    read_configs_other[dmn::Dmn_Kafka::PollTimeoutMs] = "7000";

    dmn::Dmn_Kafka consumer_other{dmn::Dmn_Kafka::Role::kConsumer,
                                  read_configs_other};

    // dmesgnet1
    // writer for DMesgNet
    dmn::Dmn_Kafka::ConfigType configs{};
    configs["bootstrap.servers"] = "localhost:9092";

    // dmesgnet1
    const dmn::Dmn_DMesgNet_Kafka dmesgnet1{"dmesg1", configs, kafka_topic};

    // dmesgnet2
    const dmn::Dmn_DMesgNet_Kafka dmesgnet2{"dmesg2", configs, kafka_topic};

    std::this_thread::sleep_for(std::chrono::seconds(5));

    // consume prior messages from topic.
    dmn::DMesgPb dmesgpb_read{};
    std::map<std::string, std::string> node_list{};
    std::map<std::string, std::string> master_list{};
    int n{};
    bool converged{false};
    const auto deadline{std::chrono::steady_clock::now() +
                        std::chrono::seconds(240)};
    while (n < 10000 && std::chrono::steady_clock::now() < deadline) {
      auto data_read{consumer_other.read()};
      if (data_read) {
        dmesgpb_read.ParseFromString(*data_read);

        int i{0};
        while (i < dmesgpb_read.body().sys().nodelist().size()) {
          auto id{dmesgpb_read.body().sys().nodelist().Get(i).identifier()};
          node_list[dmesgpb_read.body().sys().self().identifier()] = id;
          i++;
        }

        EXPECT_TRUE(i <= 1);

        master_list[dmesgpb_read.body().sys().self().identifier()] =
            dmesgpb_read.body().sys().self().masteridentifier();

        if (node_list.size() == 2) {
          std::string master{};
          bool ok{true};

          for (auto &mp : master_list) {
            if (mp.second.empty()) {
              // A node still in MasterPending has not elected a master yet;
              // an empty identifier must not count as agreement.
              ok = false;

              break;
            }

            if (!master.empty()) {
              if (master != mp.second) {
                ok = false;

                break;
              }
            }

            master = mp.second;
          }

          if (ok) {
            std::cout << "all checked\n";
            converged = true;

            break;
          }
        }
      }

      n++;
    }

    if (!converged) {
      std::cerr << "DMesgNet convergence did not complete in time; "
                   "discovered nodes:";
      for (const auto &[self, neighbor] : node_list) {
        std::cerr << " " << self << "->" << neighbor;
      }

      std::cerr << "; masters:";
      for (const auto &[self, master] : master_list) {
        std::cerr << " " << self << "=" << master;
      }

      std::cerr << "\n";
    }

    EXPECT_TRUE(converged);
  }

  google::protobuf::ShutdownProtobufLibrary();

  return RUN_ALL_TESTS();
}
