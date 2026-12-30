/**
 * Copyright © 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-test-blockingqueue-lf-pop-wait.cpp
 * @brief Spin budget before a lock-free pop parks on the tail.
 *
 * Default 0 never parks. A positive budget spins for up to that many
 * microseconds, then an indefinite pop calls m_tail.wait(). A positive
 * timeout never parks.
 */

#include <gtest/gtest.h>

#include <chrono>
#include <ctime>
#include <future>
#include <thread>
#include <vector>

#include "dmn-blockingqueue-lf.hpp"

namespace {

auto processCpu() -> std::chrono::nanoseconds {
  timespec now{};
  clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &now);

  return std::chrono::seconds(now.tv_sec) +
         std::chrono::nanoseconds(now.tv_nsec);
}

template <typename T>
auto sampleBlockedCpu(const std::future<T> &blocked)
    -> std::chrono::nanoseconds {
  if (blocked.wait_for(std::chrono::milliseconds(50)) !=
      std::future_status::timeout) {
    ADD_FAILURE() << "pop returned before the wait sample";
    return std::chrono::nanoseconds::zero();
  }

  const auto before{processCpu()};
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  const auto cpu{processCpu() - before};

  if (blocked.wait_for(std::chrono::milliseconds(0)) !=
      std::future_status::timeout) {
    ADD_FAILURE() << "pop finished during the wait sample";
  }

  return cpu;
}

} // namespace

TEST(DmnBlockingQueueLfPopWaitTest, DefaultZeroKeepsSpinning) {
  dmn::Dmn_BlockingQueue_Lf<int> queue{};
  std::promise<int> popped{};
  auto result{popped.get_future()};
  std::thread consumer{[&queue, &popped] { popped.set_value(queue.pop()); }};

  const auto cpu{sampleBlockedCpu(result)};
  queue.push(42);
  ASSERT_EQ(result.wait_for(std::chrono::seconds(2)),
            std::future_status::ready);
  EXPECT_EQ(result.get(), 42);
  consumer.join();

  // A parked pop would not burn a core for this sample. yield() still
  // switches, but the spin remains visible as process CPU.
  EXPECT_GT(cpu, std::chrono::milliseconds(50));
}

TEST(DmnBlockingQueueLfPopWaitTest, OneMicrosecondThenParksUntilPush) {
  // 1 means spin for up to 1 microsecond, then m_tail.wait().
  // Parentheses: braces would push 1 instead of setting the budget.
  dmn::Dmn_BlockingQueue_Lf<int> queue(1);
  std::promise<int> popped{};
  auto result{popped.get_future()};
  std::thread consumer{[&queue, &popped] { popped.set_value(queue.pop()); }};

  const auto cpu{sampleBlockedCpu(result)};
  queue.push(42);
  ASSERT_EQ(result.wait_for(std::chrono::seconds(2)),
            std::future_status::ready);
  EXPECT_EQ(result.get(), 42);
  consumer.join();
  EXPECT_LT(cpu, std::chrono::milliseconds(100));
}

TEST(DmnBlockingQueueLfPopWaitTest, PositiveBudgetBulkPopParksUntilPush) {
  dmn::Dmn_BlockingQueue_Lf<int> queue(1000);
  std::promise<std::vector<int>> popped{};
  auto result{popped.get_future()};
  std::thread consumer{
      [&queue, &popped] { popped.set_value(queue.pop(2, 0)); }};

  const auto cpu{sampleBlockedCpu(result)};
  queue.push(7);
  queue.push(9);
  ASSERT_EQ(result.wait_for(std::chrono::seconds(2)),
            std::future_status::ready);
  const auto items{result.get()};
  ASSERT_EQ(items.size(), 2U);
  EXPECT_EQ(items[0], 7);
  EXPECT_EQ(items[1], 9);
  consumer.join();
  EXPECT_LT(cpu, std::chrono::milliseconds(100));
}

TEST(DmnBlockingQueueLfPopWaitTest, ShutdownWakesParkedPop) {
  dmn::Dmn_BlockingQueue_Lf<int> queue(1);
  std::promise<void> entered{};
  std::promise<void> finished{};
  auto entered_result{entered.get_future()};
  auto finished_result{finished.get_future()};
  std::thread consumer{[&queue, &entered, &finished] {
    entered.set_value();
    try {
      queue.pop();
      finished.set_exception(std::make_exception_ptr(
          std::runtime_error("blocked pop returned an item after shutdown")));
    } catch (const std::runtime_error &) {
      finished.set_value();
    } catch (...) {
      finished.set_exception(std::current_exception());
    }
  }};

  ASSERT_EQ(entered_result.wait_for(std::chrono::seconds(2)),
            std::future_status::ready);
  std::this_thread::sleep_for(std::chrono::milliseconds(50));

  const auto started{std::chrono::steady_clock::now()};
  queue.shutdown();
  ASSERT_EQ(finished_result.wait_for(std::chrono::seconds(2)),
            std::future_status::ready);
  EXPECT_LT(std::chrono::steady_clock::now() - started,
            std::chrono::seconds(2));
  consumer.join();
  finished_result.get();
}

TEST(DmnBlockingQueueLfPopWaitTest, TimedPopDoesNotParkPastDeadline) {
  // A positive budget must not turn a timed pop into an unbounded wait.
  dmn::Dmn_BlockingQueue_Lf<int> queue(1);
  queue.push(7);

  std::promise<std::vector<int>> popped{};
  auto result{popped.get_future()};
  const auto started{std::chrono::steady_clock::now()};
  std::thread consumer{
      [&queue, &popped] { popped.set_value(queue.pop(3, 200000)); }};

  if (result.wait_for(std::chrono::seconds(2)) != std::future_status::ready) {
    queue.shutdown();
    consumer.join();
    FAIL() << "timed pop did not return";

    return;
  }

  consumer.join();
  const auto elapsed{std::chrono::steady_clock::now() - started};
  const auto items{result.get()};
  ASSERT_EQ(items.size(), 1U);
  EXPECT_EQ(items[0], 7);
  EXPECT_GE(elapsed, std::chrono::milliseconds(100));
  EXPECT_LT(elapsed, std::chrono::seconds(2));
}
