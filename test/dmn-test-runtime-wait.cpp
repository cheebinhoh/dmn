/**
 * Copyright © 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-test-runtime-wait.cpp
 * @brief Shows co_await waitFor running a blocking call off the runtime thread.
 *
 * A high job suspends in waitFor. A medium job must run on the runtime thread
 * while the callable blocks on a Dmn_Proc. The same job then resumes with the
 * callable's value, a void wait, and an exception thrown by the callable.
 */

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <stdexcept>
#include <string>
#include <thread>

#include "dmn-runtime.hpp"

/**
 * @brief Park a high job in waitFor and require a medium job to run during it.
 *
 * The high job must not observe the medium job before the wait, and the
 * blocking callable must not run on the runtime thread. After the wait, the
 * same coroutine receives the return value, observes a void wait, and catches
 * the callable's exception.
 */
TEST(RuntimeWait, OtherJobRunsWhileCallableBlocks) {
  auto inst{dmn::Dmn_Runtime_Manager<>::createInstance()};

  std::atomic<bool> highWaiting{false};
  std::atomic<bool> mediumRanDuringWait{false};
  std::atomic<bool> sawValue{false};
  std::atomic<bool> sawVoid{false};
  std::atomic<bool> sawError{false};
  std::atomic<bool> workerWasRuntimeThread{true};

  inst->addJob(
      [&inst, &highWaiting, &mediumRanDuringWait, &sawValue, &sawVoid,
       &sawError,
       &workerWasRuntimeThread](const auto &) -> dmn::Dmn_Runtime_Task {
        const auto runtimeThread{std::this_thread::get_id()};
        EXPECT_FALSE(mediumRanDuringWait.load());
        highWaiting.store(true);

        const auto value{co_await inst->waitFor([&] {
          const auto workerThread{std::this_thread::get_id()};
          workerWasRuntimeThread.store(workerThread == runtimeThread);
          for (int attempt{0}; attempt < 200 && !mediumRanDuringWait.load();
               ++attempt) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
          }
          return 7;
        })};

        EXPECT_FALSE(workerWasRuntimeThread.load());
        EXPECT_TRUE(mediumRanDuringWait.load());
        EXPECT_EQ(value, 7);
        sawValue.store(value == 7);

        co_await inst->waitFor([&] { sawVoid.store(true); });

        try {
          co_await inst->waitFor([] { throw std::runtime_error("blocked"); });
          ADD_FAILURE() << "waitFor exception was not rethrown";
        } catch (const std::runtime_error &error) {
          sawError.store(std::string{error.what()} == "blocked");
        }

        inst->exitMainLoop();
        co_return;
      },
      dmn::Dmn_Runtime_Job::Priority::kHigh);

  inst->addJob(
      [&highWaiting, &mediumRanDuringWait](const auto &) -> void {
        EXPECT_TRUE(highWaiting.load());
        mediumRanDuringWait.store(true);
      },
      dmn::Dmn_Runtime_Job::Priority::kMedium);

  inst->addTimedJob([&inst](const auto &) { inst->exitMainLoop(); },
                    std::chrono::seconds(5),
                    dmn::Dmn_Runtime_Job::Priority::kHigh);

  inst->enterMainLoop();

  EXPECT_TRUE(sawValue.load());
  EXPECT_TRUE(sawVoid.load());
  EXPECT_TRUE(sawError.load());
  EXPECT_TRUE(mediumRanDuringWait.load());
  EXPECT_FALSE(workerWasRuntimeThread.load());
}
