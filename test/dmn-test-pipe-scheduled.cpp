/**
 * Copyright © 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-test-pipe-scheduled.cpp
 * @brief Test deadline-scheduled writes on Dmn_Pipe.
 */

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

#include "dmn-blockingqueue-lf.hpp"
#include "dmn-pipe.hpp"

namespace {

using Pipe = dmn::Dmn_Pipe<int>;
using PipeLf = dmn::Dmn_Pipe<int, dmn::Dmn_BlockingQueue_Lf<int>>;
using Clock = std::chrono::steady_clock;

constexpr bool kEnableScheduledWrites{true};

template <typename PipeType> void expectShutdownDrainsScheduledWrite() {
  std::atomic_bool processed{};
  Clock::time_point processed_at{};
  const auto deadline{Clock::now() + std::chrono::milliseconds(60)};

  {
    PipeType pipe{"scheduled",
                  [&processed, &processed_at](int) {
                    processed_at = Clock::now();
                    processed.store(true, std::memory_order_release);
                  },
                  1, 0, kEnableScheduledWrites};
    pipe.writeAt(deadline, 1);
  }

  EXPECT_TRUE(processed.load(std::memory_order_acquire));
  EXPECT_GE(processed_at, deadline);
}

} // namespace

TEST(DmnPipeScheduledTest, RunsScheduledItemNoEarlierThanDeadline) {
  std::mutex mutex;
  Clock::time_point processed_at{};
  const auto deadline{Clock::now() + std::chrono::milliseconds(60)};

  Pipe pipe{"scheduled",
            [&mutex, &processed_at](int) {
              std::lock_guard<std::mutex> lock(mutex);

              processed_at = Clock::now();
            },
            1, 0, kEnableScheduledWrites};

  pipe.writeAt(deadline, 1);
  EXPECT_EQ(pipe.waitForEmpty(), 1);

  std::lock_guard<std::mutex> lock(mutex);

  EXPECT_GE(processed_at, deadline);
}

TEST(DmnPipeScheduledTest, EarlierScheduledWriteWakesWorkerForNewDeadline) {
  std::mutex mutex;
  std::vector<int> processed;
  Clock::time_point earlier_processed_at{};
  const auto later_deadline{Clock::now() + std::chrono::milliseconds(600)};

  Pipe pipe{"scheduled",
            [&mutex, &processed, &earlier_processed_at](int item) {
              std::lock_guard<std::mutex> lock(mutex);

              processed.push_back(item);
              if (item == 2) {
                earlier_processed_at = Clock::now();
              }
            },
            1, 0, kEnableScheduledWrites};

  pipe.writeAt(later_deadline, 1);
  std::this_thread::sleep_for(std::chrono::milliseconds(25));
  const auto earlier_deadline{Clock::now() + std::chrono::milliseconds(120)};
  pipe.writeAt(earlier_deadline, 2);

  EXPECT_EQ(pipe.waitForEmpty(), 2);

  std::lock_guard<std::mutex> lock(mutex);

  ASSERT_EQ(processed.size(), 2);
  EXPECT_EQ(processed[0], 2);
  EXPECT_EQ(processed[1], 1);
  EXPECT_GE(earlier_processed_at, earlier_deadline);
  EXPECT_LT(earlier_processed_at, later_deadline);
}

TEST(DmnPipeScheduledTest, ImmediateWritesRunBeforeFutureScheduledWrites) {
  std::mutex mutex;
  std::vector<int> processed;
  Clock::time_point immediate_processed_at{};
  const auto scheduled_deadline{Clock::now() + std::chrono::milliseconds(300)};

  Pipe pipe{"scheduled",
            [&mutex, &processed, &immediate_processed_at](int item) {
              std::lock_guard<std::mutex> lock(mutex);

              processed.push_back(item);
              if (item == 1) {
                immediate_processed_at = Clock::now();
              }
            },
            1, 0, kEnableScheduledWrites};

  pipe.writeAt(scheduled_deadline, 2);
  std::this_thread::sleep_for(std::chrono::milliseconds(25));
  pipe.write(1);

  EXPECT_EQ(pipe.waitForEmpty(), 2);

  std::lock_guard<std::mutex> lock(mutex);

  ASSERT_EQ(processed.size(), 2);
  EXPECT_EQ(processed[0], 1);
  EXPECT_EQ(processed[1], 2);
  EXPECT_LT(immediate_processed_at, scheduled_deadline);
}

TEST(DmnPipeScheduledTest, EqualDeadlinesRetainSubmissionOrder) {
  std::mutex mutex;
  std::vector<int> processed;
  const auto deadline{Clock::now() + std::chrono::milliseconds(40)};

  Pipe pipe{"scheduled",
            [&mutex, &processed](int item) {
              std::lock_guard<std::mutex> lock(mutex);

              processed.push_back(item);
            },
            1, 0, kEnableScheduledWrites};

  pipe.writeAt(deadline, 1);
  pipe.writeAt(deadline, 2);
  EXPECT_EQ(pipe.waitForEmpty(), 2);

  std::lock_guard<std::mutex> lock(mutex);

  ASSERT_EQ(processed.size(), 2);
  EXPECT_EQ(processed[0], 1);
  EXPECT_EQ(processed[1], 2);
}

TEST(DmnPipeScheduledTest, SameDeadlineItemsRunBeforeLaterDeadline) {
  std::mutex mutex;
  std::vector<int> processed;
  Clock::time_point last_same_at{};
  const auto same_deadline{Clock::now() + std::chrono::milliseconds(40)};
  const auto later_deadline{same_deadline + std::chrono::milliseconds(200)};

  Pipe pipe{"scheduled",
            [&mutex, &processed, &last_same_at](int item) {
              std::lock_guard<std::mutex> lock(mutex);

              processed.push_back(item);
              if (item == 2) {
                last_same_at = Clock::now();
              }
            },
            1, 0, kEnableScheduledWrites};

  pipe.writeAt(same_deadline, 1);
  pipe.writeAt(same_deadline, 2);
  pipe.writeAt(later_deadline, 3);

  EXPECT_EQ(pipe.waitForEmpty(), 3);

  std::lock_guard<std::mutex> lock(mutex);

  ASSERT_EQ(processed.size(), 3);
  EXPECT_EQ(processed[0], 1);
  EXPECT_EQ(processed[1], 2);
  EXPECT_EQ(processed[2], 3);
  EXPECT_GE(last_same_at, same_deadline);
  EXPECT_LT(last_same_at, later_deadline);
}

TEST(DmnPipeScheduledTest, DueItemIsAppendedBeforeALaterWrite) {
  std::mutex mutex;
  std::condition_variable cv;
  int phase{0};
  std::vector<int> processed;

  Pipe pipe{"due-joins-fifo",
            [&](int item) {
              std::unique_lock<std::mutex> lock(mutex);
              processed.push_back(item);
              if (item == 1) {
                phase = 1;
                cv.notify_all();
                cv.wait(lock, [&] { return phase >= 2; });
              } else if (item == 3) {
                phase = 3;
                cv.notify_all();
                cv.wait(lock, [&] { return phase >= 4; });
              }
            },
            1, 0, kEnableScheduledWrites};

  pipe.write(1);
  {
    std::unique_lock<std::mutex> lock(mutex);
    cv.wait(lock, [&] { return phase >= 1; });
  }

  pipe.writeAt(Clock::now(), 2);
  pipe.write(3);

  {
    std::lock_guard<std::mutex> lock(mutex);
    phase = 2;
  }
  cv.notify_all();

  {
    std::unique_lock<std::mutex> lock(mutex);
    cv.wait(lock, [&] { return phase >= 3; });
  }

  pipe.write(4);

  {
    std::lock_guard<std::mutex> lock(mutex);
    phase = 4;
  }
  cv.notify_all();

  EXPECT_EQ(pipe.waitForEmpty(), 4);

  std::lock_guard<std::mutex> lock(mutex);
  ASSERT_EQ(processed, (std::vector<int>{1, 3, 2, 4}));
}

TEST(DmnPipeScheduledTest, ReadCanTakeAppendedDueItemWhileCallbackIsLive) {
  std::mutex mutex;
  std::condition_variable cv;
  int phase{0};
  std::vector<int> processed;

  Pipe pipe{"due-readable",
            [&](int item) {
              std::unique_lock<std::mutex> lock(mutex);
              processed.push_back(item);
              if (item == 1) {
                phase = 1;
                cv.notify_all();
                cv.wait(lock, [&] { return phase >= 2; });
              } else if (item == 3) {
                phase = 3;
                cv.notify_all();
                cv.wait(lock, [&] { return phase >= 4; });
              }
            },
            1, 0, kEnableScheduledWrites};

  pipe.write(1);
  {
    std::unique_lock<std::mutex> lock(mutex);
    cv.wait(lock, [&] { return phase >= 1; });
  }

  pipe.writeAt(Clock::now(), 2);
  pipe.write(3);

  {
    std::lock_guard<std::mutex> lock(mutex);
    phase = 2;
  }
  cv.notify_all();

  {
    std::unique_lock<std::mutex> lock(mutex);
    cv.wait(lock, [&] { return phase >= 3; });
  }

  const auto item{pipe.read()};

  {
    std::lock_guard<std::mutex> lock(mutex);
    phase = 4;
  }
  cv.notify_all();

  ASSERT_TRUE(item.has_value());
  EXPECT_EQ(*item, 2);
  EXPECT_EQ(pipe.waitForEmpty(), 3);

  std::lock_guard<std::mutex> lock(mutex);
  ASSERT_EQ(processed, (std::vector<int>{1, 3}));
}

template <typename PipeType>
void expectDiscardingShutdownDropsFutureScheduledItem() {
  std::atomic_int processed{0};
  const auto deadline{Clock::now() + std::chrono::seconds(2)};
  const auto started{Clock::now()};

  {
    PipeType pipe{"discard-scheduled",
                  [&processed](int value) {
                    processed.fetch_add(value, std::memory_order_release);
                  },
                  1, 0, kEnableScheduledWrites};
    pipe.write(1);
    pipe.writeAt(deadline, 10);
    pipe.shutdownDiscardingScheduled();
    pipe.shutdownDiscardingScheduled();

    EXPECT_THROW(pipe.write(3), std::runtime_error);
    EXPECT_THROW(pipe.writeAt(Clock::now(), 4), std::runtime_error);
  }

  EXPECT_LT(Clock::now() - started, std::chrono::seconds(1));
  EXPECT_EQ(processed.load(std::memory_order_acquire), 1);
}

TEST(DmnPipeScheduledTest, DiscardingShutdownDropsFutureScheduledItem) {
  expectDiscardingShutdownDropsFutureScheduledItem<Pipe>();
}

TEST(DmnPipeScheduledTest,
     DiscardingShutdownDropsFutureScheduledItemWithLockFreeQueue) {
  expectDiscardingShutdownDropsFutureScheduledItem<PipeLf>();
}

TEST(DmnPipeScheduledTest, DiscardingShutdownWakesWaitForEmpty) {
  std::atomic_int processed{0};
  Pipe pipe{
      "discard-wait",
      [&processed](int) { processed.fetch_add(1, std::memory_order_release); },
      1, 0, kEnableScheduledWrites};
  pipe.writeAt(Clock::now() + std::chrono::seconds(2), 1);

  auto waiter{std::async(std::launch::async,
                         [&pipe]() { return pipe.waitForEmpty(); })};
  std::this_thread::sleep_for(std::chrono::milliseconds(20));

  const auto started{Clock::now()};
  pipe.shutdownDiscardingScheduled();

  ASSERT_EQ(waiter.wait_for(std::chrono::seconds(1)),
            std::future_status::ready);
  EXPECT_LT(Clock::now() - started, std::chrono::seconds(1));
  EXPECT_EQ(waiter.get(), 0);
  EXPECT_EQ(processed.load(std::memory_order_acquire), 0);
}

TEST(DmnPipeScheduledTest,
     DiscardingShutdownFinishesAdmittedCallbackAndDropsScheduled) {
  std::mutex mutex;
  std::condition_variable started_cond;
  std::condition_variable release_cond;
  bool started{false};
  bool release{false};
  std::atomic_int processed{0};

  Pipe pipe{"discard-inflight",
            [&](int value) {
              if (value == 1) {
                std::unique_lock<std::mutex> lock(mutex);
                started = true;
                started_cond.notify_one();
                release_cond.wait(lock, [&release]() { return release; });
              }

              processed.fetch_add(value, std::memory_order_release);
            },
            1, 0, kEnableScheduledWrites};

  pipe.write(1);
  {
    std::unique_lock<std::mutex> lock(mutex);
    started_cond.wait(lock, [&started]() { return started; });
  }

  pipe.writeAt(Clock::now() + std::chrono::seconds(2), 10);

  auto stopped{std::async(std::launch::async,
                          [&pipe]() { pipe.shutdownDiscardingScheduled(); })};
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  EXPECT_EQ(stopped.wait_for(std::chrono::milliseconds(50)),
            std::future_status::timeout);

  {
    std::lock_guard<std::mutex> lock(mutex);
    release = true;
    release_cond.notify_one();
  }

  const auto join_started{Clock::now()};
  ASSERT_EQ(stopped.wait_for(std::chrono::seconds(1)),
            std::future_status::ready);
  EXPECT_LT(Clock::now() - join_started, std::chrono::seconds(1));
  stopped.get();
  EXPECT_EQ(processed.load(std::memory_order_acquire), 1);
}

TEST(DmnPipeScheduledTest, DiscardingShutdownWakesOrdinaryWaitForEmpty) {
  std::mutex mutex;
  std::condition_variable started_cond;
  std::condition_variable release_cond;
  bool started{false};
  bool release{false};
  std::atomic_int processed{0};

  Pipe pipe{"ordinary-discard", [&](int) {
              std::unique_lock<std::mutex> lock(mutex);
              started = true;
              started_cond.notify_one();
              release_cond.wait(lock, [&release]() { return release; });
              processed.fetch_add(1, std::memory_order_release);
            }};
  pipe.write(1);
  {
    std::unique_lock<std::mutex> lock(mutex);
    started_cond.wait(lock, [&started]() { return started; });
  }

  auto waiter{std::async(std::launch::async,
                         [&pipe]() { return pipe.waitForEmpty(); })};
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  auto stopped{std::async(std::launch::async,
                          [&pipe]() { pipe.shutdownDiscardingScheduled(); })};

  ASSERT_EQ(waiter.wait_for(std::chrono::seconds(1)),
            std::future_status::ready);
  EXPECT_EQ(waiter.get(), 0);
  EXPECT_EQ(processed.load(std::memory_order_acquire), 0);

  {
    std::lock_guard<std::mutex> lock(mutex);
    release = true;
    release_cond.notify_one();
  }

  ASSERT_EQ(stopped.wait_for(std::chrono::seconds(1)),
            std::future_status::ready);
  stopped.get();
  EXPECT_EQ(processed.load(std::memory_order_acquire), 1);
  EXPECT_THROW(pipe.write(2), std::runtime_error);
}

TEST(DmnPipeScheduledTest, ShutdownReturnsOnlyTheProcessedPrefix) {
  std::mutex mutex;
  std::condition_variable started_cond;
  std::condition_variable release_cond;
  bool started{false};
  bool release{false};
  std::atomic_int processed{0};

  Pipe pipe{"processed-prefix",
            [&](int) {
              const auto seen{
                  processed.fetch_add(1, std::memory_order_acq_rel) + 1};
              if (seen == 1) {
                return;
              }

              std::unique_lock<std::mutex> lock(mutex);
              started = true;
              started_cond.notify_one();
              release_cond.wait(lock, [&release]() { return release; });
            },
            1};
  pipe.write(1);
  pipe.write(2);
  {
    std::unique_lock<std::mutex> lock(mutex);
    ASSERT_TRUE(started_cond.wait_for(lock, std::chrono::seconds(1),
                                      [&started]() { return started; }));
  }

  auto waiter{std::async(std::launch::async,
                         [&pipe]() { return pipe.waitForEmpty(); })};
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  auto stopped{std::async(std::launch::async, [&pipe]() {
    dmn::Dmn_Io<int> &interface{pipe};
    interface.shutdown();
  })};

  ASSERT_EQ(waiter.wait_for(std::chrono::seconds(1)),
            std::future_status::ready);
  EXPECT_EQ(waiter.get(), 1);
  EXPECT_EQ(processed.load(std::memory_order_acquire), 2);

  {
    std::lock_guard<std::mutex> lock(mutex);
    release = true;
    release_cond.notify_one();
  }

  ASSERT_EQ(stopped.wait_for(std::chrono::seconds(1)),
            std::future_status::ready);
  stopped.get();
}

TEST(DmnPipeScheduledTest, ShutdownDrainsScheduledWritesAtTheirDeadlines) {
  expectShutdownDrainsScheduledWrite<Pipe>();
}

TEST(DmnPipeScheduledTest,
     ShutdownDrainsScheduledWritesAtTheirDeadlinesWithLockFreeQueue) {
  expectShutdownDrainsScheduledWrite<PipeLf>();
}

TEST(DmnPipeScheduledTest, WriteAtRequiresScheduledMode) {
  Pipe pipe{"ordinary", [](int) {}};

  EXPECT_THROW(pipe.writeAt(Clock::now(), 1), std::logic_error);
}

TEST(DmnPipeScheduledTest, ScheduledModeAllowsEmptyProcessingTask) {
  EXPECT_NO_THROW((Pipe{"scheduled", std::function<void(int &&)>{}, 1, 0,
                        kEnableScheduledWrites}));
}

TEST(DmnPipeScheduledTest, WorksWithLockFreeUnderlyingQueue) {
  std::atomic_int processed{};
  using LockFreePipe = dmn::Dmn_Pipe<int, dmn::Dmn_BlockingQueue_Lf<int>>;

  LockFreePipe pipe{
      "scheduled",
      [&processed](int) { processed.fetch_add(1, std::memory_order_relaxed); },
      1, 0, kEnableScheduledWrites};
  pipe.writeAt(Clock::now() + std::chrono::milliseconds(30), 1);

  EXPECT_EQ(pipe.waitForEmpty(), 1);
  EXPECT_EQ(processed.load(std::memory_order_relaxed), 1);
}

TEST(DmnPipeScheduledTest, OrdinaryWorkerFailureIsRethrownByWaitForEmpty) {
  Pipe pipe{"ordinary-failure",
            [](int) { throw std::runtime_error("ordinary callback failed"); }};
  pipe.write(1);

  try {
    static_cast<void>(pipe.waitForEmpty());
    FAIL() << "waitForEmpty should rethrow the callback failure";
  } catch (const std::runtime_error &error) {
    EXPECT_STREQ(error.what(), "ordinary callback failed");
  }
}

TEST(DmnPipeScheduledTest, ScheduledWorkerFailureIsRethrownByWaitForEmpty) {
  Pipe pipe{"scheduled-failure",
            [](int) { throw std::runtime_error("scheduled callback failed"); },
            1, 0, kEnableScheduledWrites};
  pipe.writeAt(Clock::now(), 1);

  try {
    static_cast<void>(pipe.waitForEmpty());
    FAIL() << "waitForEmpty should rethrow the callback failure";
  } catch (const std::runtime_error &error) {
    EXPECT_STREQ(error.what(), "scheduled callback failed");
  }
}

TEST(DmnPipeScheduledTest,
     SynchronousProcessingFailureIsRethrownByWaitForEmpty) {
  Pipe pipe{"synchronous-failure"};
  pipe.write(1);

  EXPECT_THROW(pipe.readAndProcess([](int) {
    throw std::runtime_error("synchronous callback failed");
  }),
               std::runtime_error);
  try {
    static_cast<void>(pipe.waitForEmpty());
    FAIL() << "waitForEmpty should rethrow the callback failure";
  } catch (const std::runtime_error &error) {
    EXPECT_STREQ(error.what(), "synchronous callback failed");
  }
}

TEST(DmnPipeScheduledTest, OrdinaryFailureRejectsLaterWrite) {
  Pipe pipe{"ordinary-failure",
            [](int) { throw std::runtime_error("ordinary callback failed"); }};
  pipe.write(1);

  try {
    static_cast<void>(pipe.waitForEmpty());
    FAIL() << "waitForEmpty should rethrow the callback failure";
  } catch (const std::runtime_error &error) {
    EXPECT_STREQ(error.what(), "ordinary callback failed");
  }

  int copied{2};
  try {
    pipe.write(copied);
    FAIL() << "write should reject a failed pipe";
  } catch (const std::runtime_error &error) {
    EXPECT_STREQ(error.what(), "Dmn_Pipe: write attempted on failed pipe");
  }

  try {
    pipe.write(3);
    FAIL() << "move write should reject a failed pipe";
  } catch (const std::runtime_error &error) {
    EXPECT_STREQ(error.what(), "Dmn_Pipe: write attempted on failed pipe");
  }
}

TEST(DmnPipeScheduledTest, ScheduledFailureRejectsLaterWriteAndWriteAt) {
  Pipe pipe{"scheduled-failure",
            [](int) { throw std::runtime_error("scheduled callback failed"); },
            1, 0, kEnableScheduledWrites};
  pipe.writeAt(Clock::now(), 1);

  try {
    static_cast<void>(pipe.waitForEmpty());
    FAIL() << "waitForEmpty should rethrow the callback failure";
  } catch (const std::runtime_error &error) {
    EXPECT_STREQ(error.what(), "scheduled callback failed");
  }

  try {
    pipe.write(2);
    FAIL() << "write should reject a failed pipe";
  } catch (const std::runtime_error &error) {
    EXPECT_STREQ(error.what(), "Dmn_Pipe: write attempted on failed pipe");
  }

  try {
    pipe.writeAt(Clock::now(), 3);
    FAIL() << "writeAt should reject a failed pipe";
  } catch (const std::runtime_error &error) {
    EXPECT_STREQ(error.what(), "Dmn_Pipe: writeAt attempted on failed pipe");
  }
}

template <typename PipeType>
void expectWaitForEmptyDoesNotBlockOnLeftover(bool scheduled) {
  std::mutex mutex;
  std::condition_variable entered;
  bool in_callback{false};
  bool release{false};

  PipeType pipe{"leftover-failure",
                [&](int item) {
                  if (item != 1) {
                    return;
                  }

                  std::unique_lock<std::mutex> lock(mutex);
                  in_callback = true;
                  entered.notify_one();
                  entered.wait(lock, [&] { return release; });
                  throw std::runtime_error("callback failed");
                },
                1, 0, scheduled};
  pipe.write(1);
  pipe.write(2);
  if (scheduled) {
    pipe.writeAt(Clock::now() + std::chrono::seconds(30), 3);
  }

  {
    std::unique_lock<std::mutex> lock(mutex);
    ASSERT_TRUE(entered.wait_for(lock, std::chrono::seconds(1),
                                 [&] { return in_callback; }));
  }

  auto waiter{std::async(std::launch::async,
                         [&pipe] { static_cast<void>(pipe.waitForEmpty()); })};
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  {
    std::lock_guard<std::mutex> lock(mutex);
    release = true;
    entered.notify_one();
  }

  ASSERT_EQ(waiter.wait_for(std::chrono::seconds(1)),
            std::future_status::ready);
  try {
    waiter.get();
    FAIL() << "waitForEmpty should rethrow without draining the leftover";
  } catch (const std::runtime_error &error) {
    EXPECT_STREQ(error.what(), "callback failed");
  }

  const auto leftover{pipe.read()};
  ASSERT_TRUE(leftover);
  EXPECT_EQ(*leftover, 2);
}

template <typename PipeType> void expectShutdownWakesReadAfterFailure() {
  PipeType pipe{"reader-failure",
                [](int) { throw std::runtime_error("callback failed"); }};
  pipe.write(1);

  try {
    static_cast<void>(pipe.waitForEmpty());
    FAIL() << "waitForEmpty should rethrow the callback failure";
  } catch (const std::runtime_error &error) {
    EXPECT_STREQ(error.what(), "callback failed");
  }

  auto reader{std::async(std::launch::async, [&pipe] { return pipe.read(); })};
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  dmn::Dmn_Io<int> &interface{pipe};
  interface.shutdown();

  ASSERT_EQ(reader.wait_for(std::chrono::seconds(1)),
            std::future_status::ready);
  try {
    const auto item{reader.get()};
    if (item) {
      FAIL() << "shutdown should not deliver an item from an empty FIFO";
    }
    FAIL() << "blocked read should not report shutdown as nullopt";
  } catch (const std::runtime_error &error) {
    EXPECT_STRNE(error.what(), "callback failed");
  }
}

TEST(DmnPipeScheduledTest, OrdinaryFailureWaitDoesNotBlockOnLeftoverFifo) {
  expectWaitForEmptyDoesNotBlockOnLeftover<Pipe>(false);
}

TEST(DmnPipeScheduledTest,
     OrdinaryFailureWaitDoesNotBlockOnLeftoverFifoWithLockFreeQueue) {
  expectWaitForEmptyDoesNotBlockOnLeftover<PipeLf>(false);
}

TEST(DmnPipeScheduledTest, ScheduledFailureWaitDoesNotBlockOnLeftoverFifo) {
  expectWaitForEmptyDoesNotBlockOnLeftover<Pipe>(true);
}

TEST(DmnPipeScheduledTest,
     ScheduledFailureWaitDoesNotBlockOnLeftoverFifoWithLockFreeQueue) {
  expectWaitForEmptyDoesNotBlockOnLeftover<PipeLf>(true);
}

TEST(DmnPipeScheduledTest, ShutdownAfterFailureWakesBlockedRead) {
  expectShutdownWakesReadAfterFailure<Pipe>();
}

TEST(DmnPipeScheduledTest,
     ShutdownAfterFailureWakesBlockedReadWithLockFreeQueue) {
  expectShutdownWakesReadAfterFailure<PipeLf>();
}

TEST(DmnPipeScheduledTest,
     SynchronousFailureRejectsLaterWriteAndLeavesFifoReadable) {
  Pipe pipe{"synchronous-failure"};
  pipe.write(1);
  pipe.write(2);

  EXPECT_THROW(pipe.readAndProcess([](int item) {
    if (item == 1) {
      throw std::runtime_error("synchronous callback failed");
    }
  }),
               std::runtime_error);

  const auto leftover{pipe.read()};
  ASSERT_TRUE(leftover);
  EXPECT_EQ(*leftover, 2);

  try {
    pipe.write(3);
    FAIL() << "write should reject a failed pipe";
  } catch (const std::runtime_error &error) {
    EXPECT_STREQ(error.what(), "Dmn_Pipe: write attempted on failed pipe");
  }

  try {
    static_cast<void>(pipe.waitForEmpty());
    FAIL() << "waitForEmpty should rethrow the callback failure";
  } catch (const std::runtime_error &error) {
    EXPECT_STREQ(error.what(), "synchronous callback failed");
  }
}

TEST(DmnPipeScheduledTest, ScheduledModeWithoutTaskPromotesForRead) {
  Pipe pipe{"scheduled-read", {}, 1, 0, kEnableScheduledWrites};
  const auto deadline{Clock::now() + std::chrono::milliseconds(40)};
  pipe.writeAt(deadline, 7);

  const auto item{pipe.read()};

  ASSERT_TRUE(item);
  EXPECT_EQ(*item, 7);
  EXPECT_GE(Clock::now(), deadline);
}

TEST(DmnPipeScheduledTest, ReadSeesImmediateWriteBeforeFutureScheduledItem) {
  Pipe pipe{"scheduled-read", {}, 1, 0, kEnableScheduledWrites};
  const auto deadline{Clock::now() + std::chrono::milliseconds(400)};
  pipe.writeAt(deadline, 1);
  pipe.write(2);

  const auto first{pipe.read()};

  ASSERT_TRUE(first);
  EXPECT_EQ(*first, 2);
  EXPECT_LT(Clock::now(), deadline);
}

// Moved once by writeAt into the schedule, then again by the worker when it
// appends the due item. That second move runs under the pipe mutex before
// the FIFO push, and the mutex stays held until the push finishes.
struct PromotionProbe {
  int value{};
  std::shared_ptr<std::atomic<int>> transfers{};

  PromotionProbe() = default;
  PromotionProbe(int value, std::shared_ptr<std::atomic<int>> transfers)
      : value{value}, transfers{std::move(transfers)} {}

  PromotionProbe(const PromotionProbe &other)
      : value{other.value}, transfers{other.transfers} {
    note();
  }

  PromotionProbe(PromotionProbe &&other) noexcept
      : value{other.value}, transfers{std::move(other.transfers)} {
    note();
  }

  auto operator=(const PromotionProbe &other) -> PromotionProbe & {
    value = other.value;
    transfers = other.transfers;
    note();

    return *this;
  }

  auto operator=(PromotionProbe &&other) noexcept -> PromotionProbe & {
    value = other.value;
    transfers = std::move(other.transfers);
    note();

    return *this;
  }

  void note() const {
    if (transfers != nullptr) {
      transfers->fetch_add(1, std::memory_order_release);
    }
  }
};

TEST(DmnPipeScheduledTest, LaterWriteDoesNotPassPromotedItem) {
  using ProbePipe = dmn::Dmn_Pipe<PromotionProbe>;

  ProbePipe pipe{"scheduled-read", {}, 1, 0, kEnableScheduledWrites};
  auto transfers{std::make_shared<std::atomic<int>>(0)};
  const auto deadline{Clock::now() + std::chrono::milliseconds(40)};

  pipe.writeAt(deadline, PromotionProbe{1, transfers});
  const auto queued{transfers->load(std::memory_order_acquire)};
  // A sleep past the deadline is not promotion. On a busy runner the worker
  // can still be unscheduled, and write() then enters the empty FIFO first.
  const auto limit{Clock::now() + std::chrono::seconds(2)};

  while (transfers->load(std::memory_order_acquire) == queued) {
    if (Clock::now() >= limit) {
      FAIL() << "worker did not promote the due item";
      return;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  pipe.write(PromotionProbe{2, nullptr});

  const auto first{pipe.read()};
  ASSERT_TRUE(first);
  EXPECT_EQ(first->value, 1);

  const auto second{pipe.read()};
  ASSERT_TRUE(second);
  EXPECT_EQ(second->value, 2);
}

TEST(DmnPipeScheduledTest, ShutdownWithoutTaskDoesNotWaitForFutureDeadline) {
  const auto started{Clock::now()};

  {
    Pipe pipe{"scheduled-no-fn", {}, 1, 0, kEnableScheduledWrites};
    pipe.writeAt(Clock::now() + std::chrono::seconds(2), 1);
  }

  EXPECT_LT(Clock::now() - started, std::chrono::milliseconds(500));
}

TEST(DmnPipeScheduledTest, DueItemIsNotReadableWhileCallbackIsBusy) {
  std::mutex mutex;
  std::condition_variable entered;
  bool in_callback{false};
  bool release{false};

  Pipe pipe{"scheduled-direct",
            [&](int item) {
              if (item != 1) {
                return;
              }

              std::unique_lock<std::mutex> lock(mutex);
              in_callback = true;
              entered.notify_one();
              entered.wait(lock, [&] { return release; });
            },
            1, 0, kEnableScheduledWrites};
  pipe.write(1);

  {
    std::unique_lock<std::mutex> lock(mutex);
    ASSERT_TRUE(entered.wait_for(lock, std::chrono::seconds(1),
                                 [&] { return in_callback; }));
  }

  const auto deadline{Clock::now() + std::chrono::milliseconds(30)};
  pipe.writeAt(deadline, 2);
  std::this_thread::sleep_until(deadline + std::chrono::milliseconds(40));

  // The due item stays with the worker until fn returns. read() must not
  // take it while that callback is still running.
  const auto stolen{pipe.read(1, 20000)};
  EXPECT_TRUE(stolen.empty());

  {
    std::lock_guard<std::mutex> lock(mutex);
    release = true;
    entered.notify_one();
  }

  EXPECT_EQ(pipe.waitForEmpty(), 2);
}

TEST(DmnPipeScheduledTest, DueItemRemainsReadableAfterCallbackFailure) {
  std::mutex mutex;
  std::condition_variable entered;
  bool in_callback{false};
  bool release{false};

  Pipe pipe{"scheduled-failure-read",
            [&](int) {
              std::unique_lock<std::mutex> lock(mutex);
              in_callback = true;
              entered.notify_one();
              entered.wait(lock, [&] { return release; });
              throw std::runtime_error("callback failed");
            },
            1, 0, kEnableScheduledWrites};
  pipe.write(1);

  {
    std::unique_lock<std::mutex> lock(mutex);
    ASSERT_TRUE(entered.wait_for(lock, std::chrono::seconds(1),
                                 [&] { return in_callback; }));
  }

  const auto deadline{Clock::now() + std::chrono::milliseconds(40)};
  pipe.writeAt(deadline, 9);

  {
    std::lock_guard<std::mutex> lock(mutex);
    release = true;
    entered.notify_one();
  }

  try {
    static_cast<void>(pipe.waitForEmpty());
    FAIL() << "waitForEmpty should rethrow the callback failure";
  } catch (const std::runtime_error &error) {
    EXPECT_STREQ(error.what(), "callback failed");
  }

  const auto item{pipe.read()};
  ASSERT_TRUE(item);
  EXPECT_EQ(*item, 9);
  EXPECT_GE(Clock::now(), deadline);
}

int main(int argc, char *argv[]) {
  ::testing::InitGoogleTest(&argc, argv);

  return RUN_ALL_TESTS();
}
