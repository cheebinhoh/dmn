/**
 * Copyright © 2025 - 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-test-dmesgnet-8.cpp
 * @brief Unit test verifying replay of a prior message to a new handler.
 *
 * The test exercises the Dmn_DMesgNet topic cache without depending on a
 * timing-sensitive network handshake. Multi-node admission and delivery are
 * covered by the dedicated Dmn_DMesgNet integration tests.
 */

#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <utility>

#include "dmn-dmesgnet.hpp"

#include "proto/dmn-dmesg-type.pb.h"
#include "proto/dmn-dmesg.pb.h"

TEST(DmnDmesgNetTest, ReplaysPriorTopicMessageToNewHandler) {
  std::mutex callback_mutex;
  std::condition_variable callback_condition;
  bool message_received{};
  dmn::DMesgPb received_message{};
  dmn::Dmn_DMesgNet dmesgnet{"dmesg-1"};

  auto write_handle{dmesgnet.openHandler("dmesg-1-handler", "counter sync")};

  dmn::DMesgPb dmesgpb{};
  dmesgpb.set_topic("counter sync");
  dmesgpb.set_type(dmn::DMesgTypePb::message);
  dmesgpb.set_sourceidentifier("handler-1");
  dmesgpb.mutable_body()->set_message("Hello dmesg async");
  write_handle->write(dmesgpb);
  ASSERT_EQ(write_handle->getTopicRunningCounter("counter sync"), 1U);

  auto read_handle{dmesgnet.openHandler(
      "dmesg-2-handler", "counter sync", nullptr,
      [&callback_mutex, &callback_condition, &message_received,
       &received_message](dmn::DMesgPb data) {
        {
          std::lock_guard lock{callback_mutex};
          message_received = true;
          received_message = std::move(data);
        }
        callback_condition.notify_all();
      })};

  {
    std::unique_lock lock{callback_mutex};
    ASSERT_TRUE(callback_condition.wait_for(
        lock, std::chrono::seconds(5),
        [&message_received] { return message_received; }));
  }

  EXPECT_EQ(received_message.body().message(), dmesgpb.body().message());

  dmesgnet.closeHandler(read_handle);
  dmesgnet.closeHandler(write_handle);
}

int main(int argc, char *argv[]) {
  ::testing::InitGoogleTest(&argc, argv);

  const int result{RUN_ALL_TESTS()};

  google::protobuf::ShutdownProtobufLibrary();

  return result;
}
