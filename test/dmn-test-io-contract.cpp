/**
 * Copyright © 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-test-io-contract.cpp
 * @brief Focused contract tests for Dmn_Io and synchronous Dmn_Pipe APIs.
 */

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

#include "dmn-io.hpp"
#include "dmn-pipe.hpp"

namespace {

class TestIo : public dmn::Dmn_Io<int> {
public:
  auto read() -> std::optional<int> override { return {}; }
  void write(const int &) override {}
  void write(int &&) override {}
};

} // namespace

TEST(DmnIoContract, DefaultBulkReadReturnsEmptyVector) {
  TestIo io;
  dmn::Dmn_Io<int> &interface = io;

  EXPECT_TRUE(interface.read(3).empty());
}

TEST(DmnPipeContract, SynchronousReadPreservesFIFOAndCountsCompletedItems) {
  dmn::Dmn_Pipe<std::string> pipe{"synchronous"};
  std::string copied{"copy"};
  std::string moved{"move"};

  pipe.write(copied);
  pipe.write(std::move(moved));

  const auto first{pipe.read()};
  const auto second{pipe.read()};

  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(*first, "copy");
  EXPECT_EQ(*second, "move");
  EXPECT_EQ(pipe.waitForEmpty(), 2);
}

TEST(DmnPipeContract, BulkReadReturnsAvailablePartialBatchAfterTimeout) {
  dmn::Dmn_Pipe<int> pipe{"bulk-timeout"};
  pipe.write(1);

  const auto partial{pipe.read(2, 1000)};
  const auto empty{pipe.read(1, 1000)};

  ASSERT_EQ(partial.size(), 1);
  EXPECT_EQ(partial.front(), 1);
  EXPECT_TRUE(empty.empty());
  EXPECT_EQ(pipe.waitForEmpty(), 1);
}

TEST(DmnPipeContract, BulkReadReturnsRequestedBatchWhenAlreadyAvailable) {
  dmn::Dmn_Pipe<int> pipe{"bulk-ready"};
  pipe.write(1);
  pipe.write(2);

  const auto batch{pipe.read(2, 1000)};

  ASSERT_EQ(batch.size(), 2);
  EXPECT_EQ(batch[0], 1);
  EXPECT_EQ(batch[1], 2);
  EXPECT_EQ(pipe.waitForEmpty(), 2);
}

TEST(DmnPipeContract, ShutdownRejectsSubsequentReadAndWrite) {
  dmn::Dmn_Pipe<int> pipe{"closed"};
  dmn::Dmn_Io<int> &interface = pipe;
  interface.shutdown();

  EXPECT_THROW(static_cast<void>(pipe.read()), std::runtime_error);
  EXPECT_THROW(pipe.write(1), std::runtime_error);
}

TEST(DmnPipeContract, EmptyReadAndProcessDoesNotDropItems) {
  dmn::Dmn_Pipe<int> pipe{"empty-callback"};
  pipe.write(1);

  EXPECT_THROW(pipe.readAndProcess({}), std::logic_error);

  const auto item{pipe.read()};
  ASSERT_TRUE(item.has_value());
  EXPECT_EQ(*item, 1);
}

TEST(DmnPipeContract, OrdinaryShutdownWakesAccountingWait) {
  struct Release {
    std::mutex mutex{};
    std::condition_variable cv{};
    bool go{false};

    void signal() {
      std::lock_guard<std::mutex> lock(mutex);
      go = true;
      cv.notify_all();
    }

    void wait() {
      std::unique_lock<std::mutex> lock(mutex);
      cv.wait(lock, [this] { return go; });
    }
  };

  Release release{};
  std::atomic<bool> entered{false};
  dmn::Dmn_Pipe<int> pipe{"accounting-wait", [&release, &entered](int) {
                            entered.store(true);
                            release.wait();
                          }};

  pipe.write(1);
  while (!entered.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  auto waiter{
      std::async(std::launch::async, [&pipe] { return pipe.waitForEmpty(); })};
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  auto stopper{std::async(std::launch::async, [&pipe] {
    dmn::Dmn_Io<int> &interface{pipe};
    interface.shutdown();
  })};
  const auto waiterStatus{waiter.wait_for(std::chrono::seconds(1))};

  release.signal();
  ASSERT_EQ(stopper.wait_for(std::chrono::seconds(1)),
            std::future_status::ready);
  ASSERT_EQ(waiterStatus, std::future_status::ready);
  EXPECT_EQ(waiter.get(), static_cast<uint64_t>(1));
}

TEST(DmnPipeContract, ShutdownWakesBlockedReadWithRuntimeError) {
  dmn::Dmn_Pipe<int> pipe{"blocked-read"};
  auto reader{std::async(std::launch::async, [&pipe] { return pipe.read(); })};
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  dmn::Dmn_Io<int> &interface = pipe;
  interface.shutdown();

  ASSERT_EQ(reader.wait_for(std::chrono::seconds(1)),
            std::future_status::ready);
  EXPECT_THROW(static_cast<void>(reader.get()), std::runtime_error);
}

int main(int argc, char *argv[]) {
  ::testing::InitGoogleTest(&argc, argv);

  return RUN_ALL_TESTS();
}
