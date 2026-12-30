/**
 * Copyright © 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-test-blockingqueue-mt-notify.cpp
 * @brief Test that a bulk pop cannot consume the only wake of a single pop.
 */

#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <exception>
#include <future>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include "dmn-blockingqueue-mt.hpp"

namespace {

class ParkProbe final : public dmn::Dmn_BlockingQueue_Mt<int> {
public:
  void waitUntilWaitPredicate(std::thread::id id) {
    std::unique_lock<std::mutex> lock(m_mu);
    m_cv.wait(lock, [&] { return m_closed_checks[id] >= 3; });
  }

protected:
  auto isInflightGuardClosed() -> bool override {
    const auto closed{dmn::Dmn_BlockingQueue_Mt<int>::isInflightGuardClosed()};

    // Ticket admission calls this twice before the queue mutex. The third
    // call is the wait predicate, which runs while that mutex is held and
    // before the thread parks.
    {
      std::lock_guard<std::mutex> lock(m_mu);
      ++m_closed_checks[std::this_thread::get_id()];
      m_cv.notify_all();
    }

    return closed;
  }

private:
  std::mutex m_mu{};
  std::condition_variable m_cv{};
  std::map<std::thread::id, int> m_closed_checks{};
};

} // namespace

TEST(DmnBlockingQueueMtNotifyTest, BulkWaiterDoesNotHideQueuedItemFromPop) {
  ParkProbe queue{};
  std::promise<std::vector<int>> bulk_promise{};
  auto bulk_result{bulk_promise.get_future()};
  std::promise<int> single_promise{};
  auto single_result{single_promise.get_future()};

  std::thread bulk{[&] {
    try {
      bulk_promise.set_value(queue.pop(2));
    } catch (...) {
      bulk_promise.set_exception(std::current_exception());
    }
  }};
  queue.waitUntilWaitPredicate(bulk.get_id());

  std::thread single{[&] {
    try {
      single_promise.set_value(queue.pop());
    } catch (...) {
      single_promise.set_exception(std::current_exception());
    }
  }};
  queue.waitUntilWaitPredicate(single.get_id());

  // Both threads have evaluated the wait predicate. push blocks until the
  // single pop releases the queue mutex into its wait, so the notify cannot
  // land before that pop is parked. The bulk pop parked first.
  queue.push(1);

  const auto single_status{single_result.wait_for(std::chrono::seconds(2))};
  if (single_status != std::future_status::ready) {
    queue.shutdown();
    bulk.join();
    single.join();
    FAIL() << "single pop stayed blocked while one item was queued";
    return;
  }

  EXPECT_EQ(single_result.get(), 1);
  EXPECT_EQ(bulk_result.wait_for(std::chrono::milliseconds(50)),
            std::future_status::timeout);

  queue.push(2);
  queue.push(3);
  ASSERT_EQ(bulk_result.wait_for(std::chrono::seconds(2)),
            std::future_status::ready);
  const auto batch{bulk_result.get()};
  ASSERT_EQ(batch.size(), 2u);
  EXPECT_EQ(batch[0], 2);
  EXPECT_EQ(batch[1], 3);

  bulk.join();
  single.join();
}
