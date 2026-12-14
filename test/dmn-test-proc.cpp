/**
 * Copyright © 2025 - 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-test-proc.cpp
 * @brief Unit tests for Dmn_Proc lifecycle, signals, and exceptions.
 */

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <future>
#include <mutex>
#include <pthread.h>
#include <stdexcept>
#include <thread>

#include "dmn-proc.hpp"

namespace {

struct NonStandardFailure {};

class TestDmnProc : public dmn::Dmn_Proc {
public:
  using Dmn_Proc::Dmn_Proc;
  using Dmn_Proc::stopExec;
};

void runDefaultPolicyFailure() {
  dmn::Dmn_Proc proc{"legacy-terminate",
                     [] { throw std::runtime_error("legacy task failure"); }};
  proc.exec();
  proc.wait();
}

} // namespace

TEST(DmnProc, CapturesStandardTaskExceptionForJoiner) {
  dmn::Dmn_Proc proc{
      "throw-standard", [] { throw std::runtime_error("task failure"); },
      dmn::Dmn_Proc::ExceptionPolicy::kCaptureAndRethrowFromWait};

  EXPECT_FALSE(proc.isJoinable());
  ASSERT_TRUE(proc.exec());
  EXPECT_TRUE(proc.isJoinable());
  EXPECT_THROW(proc.wait(), std::runtime_error);
  EXPECT_FALSE(proc.isJoinable());

  ASSERT_TRUE(proc.exec([] {}));
  EXPECT_TRUE(proc.wait());
  EXPECT_FALSE(proc.isJoinable());
}

TEST(DmnProc, CapturesNonStandardTaskExceptionForJoiner) {
  dmn::Dmn_Proc proc{
      "throw-non-standard", [] { throw NonStandardFailure{}; },
      dmn::Dmn_Proc::ExceptionPolicy::kCaptureAndRethrowFromWait};

  ASSERT_TRUE(proc.exec());
  EXPECT_THROW(proc.wait(), NonStandardFailure);
  EXPECT_FALSE(proc.isJoinable());
}

TEST(DmnProc, StartsWithEnabledDeferredCancellation) {
  std::promise<std::array<int, 4>> result;
  auto future{result.get_future()};
  dmn::Dmn_Proc proc{
      "cancellation-defaults", [&] {
        int previousState{};
        int previousType{};
        const int stateError{
            pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &previousState)};
        const int typeError{
            pthread_setcanceltype(PTHREAD_CANCEL_DEFERRED, &previousType)};
        result.set_value({stateError, previousState, typeError, previousType});
      }};
  ASSERT_TRUE(proc.exec());
  const auto values{future.get()};
  EXPECT_EQ(values[0], 0);
  EXPECT_EQ(values[1], PTHREAD_CANCEL_ENABLE);
  EXPECT_EQ(values[2], 0);
  EXPECT_EQ(values[3], PTHREAD_CANCEL_DEFERRED);
  EXPECT_TRUE(proc.wait());
}

TEST(DmnProc, StopExecPreservesDeferredCancellation) {
  TestDmnProc proc{"cancel",
                   [] {
                     while (true) {
                       dmn::Dmn_Proc::yield();
                     }
                   },
                   dmn::Dmn_Proc::ExceptionPolicy::kCaptureAndRethrowFromWait};

  ASSERT_TRUE(proc.exec());
  EXPECT_TRUE(proc.stopExec());
}

/**
 * @brief Verify a client-owned atomic flag can stop a task before wait joins.
 *
 * Dmn_Proc does not provide a cooperative stop API; the task and its owner
 * share and synchronize the stop state.
 */
TEST(DmnProc, ClientFlagLetsTaskExitCooperativelyBeforeWait) {
  std::condition_variable startedCondition;
  std::mutex startedMutex;
  bool started{};
  std::atomic<bool> stopRequested{};
  std::atomic<bool> completed{};
  dmn::Dmn_Proc proc{
      "client-cooperative-stop",
      [&] {
        {
          std::lock_guard lock{startedMutex};

          started = true;
        }

        startedCondition.notify_one();
        while (!stopRequested.load(std::memory_order_acquire)) {
          std::this_thread::yield();
        }

        completed.store(true, std::memory_order_release);
      },
      dmn::Dmn_Proc::ExceptionPolicy::kCaptureAndRethrowFromWait};

  ASSERT_TRUE(proc.exec());

  std::unique_lock lock{startedMutex};
  const bool taskStarted{startedCondition.wait_for(
      lock, std::chrono::seconds(2), [&started] { return started; })};
  lock.unlock();

  stopRequested.store(true, std::memory_order_release);

  EXPECT_TRUE(taskStarted);
  EXPECT_TRUE(proc.wait());
  EXPECT_TRUE(completed.load(std::memory_order_acquire));
}

TEST(DmnProc, ExposesWorkerThreadIdAfterTaskCompletes) {
  std::promise<dmn::Dmn_Proc::ThreadId> workerIdPromise;
  auto workerIdFuture{workerIdPromise.get_future()};
  std::promise<void> finishPromise;
  auto finishFuture{finishPromise.get_future().share()};
  dmn::Dmn_Proc proc{
      "worker-id",
      [&] {
        workerIdPromise.set_value(std::this_thread::get_id());
        finishFuture.wait();
      },
      dmn::Dmn_Proc::ExceptionPolicy::kCaptureAndRethrowFromWait};

  EXPECT_EQ(proc.getThreadId(), dmn::Dmn_Proc::ThreadId{});
  ASSERT_TRUE(proc.exec());
  ASSERT_EQ(workerIdFuture.wait_for(std::chrono::seconds(2)),
            std::future_status::ready);
  const auto workerId{workerIdFuture.get()};
  EXPECT_NE(workerId, dmn::Dmn_Proc::ThreadId{});
  EXPECT_EQ(proc.getThreadId(), workerId);

  finishPromise.set_value();
  EXPECT_TRUE(proc.wait());
  EXPECT_EQ(proc.getThreadId(), workerId);
}

TEST(DmnProc, ZeroSignalProbesWorkerWithoutQueuing) {
  using namespace std::chrono_literals;

  dmn::Dmn_Proc idle{"idle-probe"};
  EXPECT_FALSE(idle.sendSignal(0));
  EXPECT_FALSE(idle.sendSignal(SIGUSR2));

  std::promise<void> started;
  auto startedFuture{started.get_future()};
  std::promise<void> observeProbe;
  auto observeProbeFuture{observeProbe.get_future()};
  std::promise<bool> pendingAfterProbe;
  auto pendingAfterProbeFuture{pendingAfterProbe.get_future()};
  std::promise<void> observeSend;
  auto observeSendFuture{observeSend.get_future()};
  std::promise<int> received;
  auto receivedFuture{received.get_future()};

  dmn::Dmn_Proc proc{"probe", [&] {
                       sigset_t blocked{};
                       sigemptyset(&blocked);
                       sigaddset(&blocked, SIGUSR2);
                       pthread_sigmask(SIG_BLOCK, &blocked, nullptr);
                       started.set_value();

                       observeProbeFuture.wait();
                       sigset_t pending{};
                       sigpending(&pending);
                       pendingAfterProbe.set_value(
                           sigismember(&pending, SIGUSR2) == 1);

                       observeSendFuture.wait();
                       int signo{};
                       sigwait(&blocked, &signo);
                       received.set_value(signo);
                     }};

  ASSERT_TRUE(proc.exec());
  ASSERT_EQ(startedFuture.wait_for(2s), std::future_status::ready);

  EXPECT_TRUE(proc.sendSignal(0));
  observeProbe.set_value();
  EXPECT_FALSE(pendingAfterProbeFuture.get());

  ASSERT_TRUE(proc.sendSignal(SIGUSR2));
  observeSend.set_value();
  ASSERT_EQ(receivedFuture.wait_for(2s), std::future_status::ready);
  EXPECT_EQ(receivedFuture.get(), SIGUSR2);

  EXPECT_TRUE(proc.wait());
  EXPECT_FALSE(proc.sendSignal(0));
  EXPECT_FALSE(proc.sendSignal(SIGUSR2));
}

TEST(DmnProc, ZeroSignalAfterReturnFollowsNativeLifetime) {
  using namespace std::chrono_literals;

  std::promise<void> finished;
  auto finishedFuture{finished.get_future()};
  dmn::Dmn_Proc proc{"returned-probe", [&] { finished.set_value(); }};

  ASSERT_TRUE(proc.exec());
  ASSERT_EQ(finishedFuture.wait_for(2s), std::future_status::ready);
#if !defined(__APPLE__)
  // Linux keeps a joinable thread signalable until pthread_join. Darwin can
  // return ESRCH as soon as the thread function has exited, and that exit
  // races with this observation, so the pre-join result is not asserted there.
  EXPECT_TRUE(proc.sendSignal(0));
#endif
  EXPECT_TRUE(proc.wait());
  EXPECT_FALSE(proc.sendSignal(0));
}

TEST(DmnProc, NegativeSignalIsRejected) {
  dmn::Dmn_Proc proc{"negative-signal", [] {}};
  EXPECT_DEBUG_DEATH((void)proc.sendSignal(-1), "");
}

TEST(DmnProc, DefaultPolicyPreservesTerminateBehavior) {
  EXPECT_DEATH(runDefaultPolicyFailure(), "");
}

int main(int argc, char *argv[]) {
  ::testing::InitGoogleTest(&argc, argv);

  return RUN_ALL_TESTS();
}
