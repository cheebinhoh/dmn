/**
 * Copyright © 2025 - 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-blockingqueue-mt.hpp
 * @brief Thread-safe FIFO blocking queue interface for passing items between
 * threads.
 *
 * Overview
 * --------
 * Dmn_BlockingQueue_Mt<T> is a thread-safe FIFO queue implementation intended
 * for use by producer and consumer threads. Key behavioral properties:
 *  - push operations do not wait for a consumer. They may wait for the mutex.
 *  - pop operations may block waiting for data (either indefinitely or with a
 *    timeout, depending on the API used).
 *
 * Synchronization and semantics
 * -----------------------------
 * - A mutex (m_mutex) protects the internal std::deque<T> m_queue and
 *   associated counters (m_push_count, m_pop_count).
 *
 * - Two condition variables are used:
 *   - m_not_empty_cond: signaled on push and when a pop leaves items.
 *     pop(), popOptional(), and pop(count, timeout) wait on it. Those
 *     waits do not share one predicate, so every signal is notify_all.
 *     notify_one can wake a bulk waiter that still needs more items; that
 *     waiter sleeps again and does not wake the others.
 *   - m_empty_cond: signaled when the queue becomes empty; used by
 *     waitForEmpty() to wait until all outstanding items have been consumed.
 *
 * - Counters:
 *   - m_push_count: incremented on every successful push. This is useful for
 *     accounting how many items have entered the buffer in total.
 *   - m_pop_count: incremented on every successful pop. waitForEmpty() asserts
 *     m_pop_count == m_push_count only when it returns because the queue is
 *     empty. Shutdown or abandonWaitForEmpty() can return with items left.
 *
 * - shutdown() sets the shutdown flag while holding m_mutex, then notifies,
 *   then waits for admitted push() and pop() tickets. waitForEmpty() does
 *   not take a ticket, so shutdown wakes it but does not wait for it.
 *   push(), pop(), and waitForEmpty() register a pthread cleanup handler
 *   that unlocks m_mutex if cancellation still owns it. Darwin cancellation
 *   does not run std::unique_lock destructors, so without that handler
 *   shutdown() would deadlock on the mutex a cancelled waiter abandoned.
 *
 * Blocking and timeout semantics
 * ------------------------------
 * - pop(): Blocks until an item is available or shutdown is set. An item
 *   already queued when the call looks is returned, including after
 *   shutdown. A waiting call does not take an item if the shutdown flag is
 *   already set when the wait returns, even if the deque is not empty.
 *   The base pop() then throws std::runtime_error.
 *
 * - popNoWait(): Returns the front item without waiting, including after
 *   shutdown. Returns std::nullopt only when the queue is empty. Shutdown
 *   does not detach this queue.
 *
 * - pop(count, timeout):
 *   This function attempts to retrieve up to `count` items:
 *     1. If the queue already contains >= count items, it returns exactly
 *        `count` items immediately.
 *     2. If it contains fewer than `count` items, including zero, it waits
 *        until `count` items are present, shutdown begins, or the timeout
 *        ends:
 *        - timeout == 0: wait until `count` items are available or shutdown
 *          begins.
 *        - timeout > 0: wait up to `timeout` microseconds.
 *     3. After that wait it returns up to `count` items currently queued.
 *        That may be the full count, a partial batch, or an empty vector.
 *        A call that starts after shutdown is rejected before it waits.
 *
 *   Note: A positive timeout is only the condition wait, measured when that
 *   wait starts. Time spent moving items afterward is not charged. If the
 *   queue already has `count` items, there is no wait. A zero timeout means
 *   "wait forever". push() and a pop that leaves items call notify_all
 *   on the condition shared with pop(). A bulk waiter and a single-item
 *   pop do not share a predicate, so waking only one waiter can leave the
 *   single-item pop blocked while an item is queued.
 *
 * Implementation notes
 * --------------------
 * - The queue uses an unbounded std::deque<T>. There is no programmatic
 *   limit beyond available memory and the semantics of the stored type T.
 *
 * - The class deletes copy and move constructors / assignment operators to
 *   ensure unique ownership of the synchronization primitives and avoid
 *   incidental sharing between objects.
 */

#ifndef DMN_BLOCKINGQUEUE_MT_HPP_
#define DMN_BLOCKINGQUEUE_MT_HPP_

#include "dmn-blockingqueue.hpp"

#include "dmn-inflight-guard.hpp"
#include "dmn-proc.hpp"
#include "dmn-util.hpp"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <ctime>
#include <deque>
#include <exception>
#include <initializer_list>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

// libstdc++ represents pthread cancellation with a forced-unwind exception.
#if defined(__GLIBCXX__)
#include <cxxabi.h>
#endif

namespace dmn {

/**
 * @brief Thread-safe FIFO buffer.
 *
 * Template parameter T is the stored item type.
 */
template <typename T = std::string>
class Dmn_BlockingQueue_Mt
    : public Dmn_BlockingQueue<Dmn_BlockingQueue_Mt<T>, T>,
      private Dmn_Inflight_Guard<> {
  friend class Dmn_BlockingQueue<Dmn_BlockingQueue_Mt<T>, T>;

  using Inflight_Guard_Ticket = std::unique_ptr<Dmn_Inflight_Guard<>::Ticket>;

public:
  using Dmn_BlockingQueue<Dmn_BlockingQueue_Mt<T>, T>::isShutdown;
  using Dmn_BlockingQueue<Dmn_BlockingQueue_Mt<T>, T>::pop;
  using Dmn_BlockingQueue<Dmn_BlockingQueue_Mt<T>, T>::push;

  Dmn_BlockingQueue_Mt();
  Dmn_BlockingQueue_Mt(std::initializer_list<T> list);
  virtual ~Dmn_BlockingQueue_Mt() noexcept;

  Dmn_BlockingQueue_Mt(const Dmn_BlockingQueue_Mt<T> &obj) = delete;
  Dmn_BlockingQueue_Mt<T> &
  operator=(const Dmn_BlockingQueue_Mt<T> &obj) = delete;
  Dmn_BlockingQueue_Mt(Dmn_BlockingQueue_Mt<T> &&obj) = delete;
  Dmn_BlockingQueue_Mt<T> &operator=(Dmn_BlockingQueue_Mt<T> &&obj) = delete;

  /**
   * @brief Pop multiple items from the queue with optional timeout semantics.
   *
   * Detailed semantics:
   * - count > 0 is required (asserted).
   * - If the queue already has >= count items, return exactly count items.
   * - If it has fewer than count items, including zero, wait until count
   *   items are present, shutdown begins, or the timeout ends.
   *   - timeout == 0: wait until count items are available or shutdown begins.
   *   - timeout > 0: wait up to timeout microseconds. That bound is only
   *     the condition wait. Time spent moving items is not charged.
   * - After the wait, return up to @p count items currently queued. That may
   *   be the full count, a partial batch, or an empty vector. This does not
   *   throw merely because shutdown began.
   * - A call that starts after shutdown is rejected before it waits.
   *
   * The returned vector contains moved items removed from the queue.
   *
   * @param count   Number of desired items (must be > 0).
   * @param timeout Timeout in microseconds for waiting for the full count.
   * A value of 0 means wait forever.
   *
   * @return Vector of items (size == count on success without timeout, or up
   * to count after timeout or shutdown).
   */
  virtual auto pop(size_t count, long timeout = 0) -> std::vector<T> override;

  /**
   * @brief Signal all waiting threads to wake up and return.
   *
   * Sets the shutdown flag while holding @c m_mutex, then notifies
   * @c m_empty_cond and @c m_not_empty_cond, then waits for admitted
   * push() and pop() tickets. @c waitForEmpty() does not take a ticket.
   * This call wakes it, but does not wait for it to leave. The lock closes
   * the lost-wakeup window where a waiter has already evaluated its
   * predicate but has not yet entered the wait. Admitted @c push(),
   * @c pop(), and @c waitForEmpty() calls register a pthread cleanup
   * handler that unlocks @c m_mutex if cancellation still owns it. That is
   * required on Darwin, where cancellation does not run
   * @c std::unique_lock destructors.
   *
   * This is public. Any owner may call it. The destructor calls it when
   * shutdown has not already begun. It does not wait for an epoch. This
   * queue has none.
   */
  virtual void shutdown() override;

  /**
   * @brief Wait until the queue is empty, or until waiting should stop.
   *
   * This blocks until the queue is empty, shutdown is set, or
   * @c abandonWaitForEmpty() is true. The pop/push equality assert applies
   * only when the queue is empty. This call does not take an in-flight
   * ticket. shutdown() wakes it and does not wait for it to return.
   *
   * @return @c m_pop_count, the number of successful pops. That equals
   * @c m_push_count only when the queue is empty. Shutdown or
   * @c abandonWaitForEmpty() can return a smaller count while items remain.
   */
  virtual auto waitForEmpty() -> uint64_t override;

protected:
  /**
   * @brief Return @c true if the queue has been shut down
   * (@c m_shutdown_flag is set), @c false otherwise.
   *
   * Implements the @c Dmn_Inflight_Guard closed-state predicate.
   *
   * @return @c true when the queue is shut down.
   */
  auto isInflightGuardClosed() -> bool override;

  void notifyWaitForEmpty() override;

  /**
   * @brief Internal helper that optionally blocks waiting for an item.
   *
   * @param wait If true, block until an item is available or shutdown is
   * set; otherwise return std::nullopt immediately if empty.
   *
   * @return The front item, or std::nullopt. An item already queued is
   * returned, including after shutdown. A waiting call that wakes with the
   * shutdown flag already set returns std::nullopt and leaves any item
   * queued during that wake.
   */
  virtual auto popOptional(bool wait) -> std::optional<T> override;

  /**
   * @brief Wrapper call to pushImpl to copy and enqueue the item into the
   * queue.
   *
   * @param item The item to be enqueued.
   */
  void pushCopy(const T &item) override;

  /**
   * @brief Wrapper call to pushImpl to move and enqueue the item into the
   * queue.
   *
   * @param item The item to be enqueued.
   */
  void pushMove(T &&item) override;

private:
  /**
   * @brief pthread cleanup handler that resets the inflight-guard ticket.
   *
   * Registered with @c DMN_PROC_CLEANUP_PUSH to ensure the in-flight ticket
   * is released if the thread is cancelled while inside a push/pop call.
   *
   * @param arg Pointer to an @c Inflight_Guard_Ticket to reset.
   */
  static void cleanup_thunk_inflight(void *arg);

  /**
   * @brief Unlock a @c unique_lock abandoned by thread cancellation.
   *
   * Registered around every section that holds @c m_mutex across a
   * cancellation point (@c testcancel(), @c condition_variable::wait, and
   * @c wait_for). Darwin cancellation does not run C++ destructors. A
   * waiter blocked in @c pthread_cond_wait re-locks @c m_mutex and then
   * exits, so @c shutdown() would deadlock on that mutex. The handler
   * unlocks only when the lock is still owned, so a libstdc++ forced
   * unwind that already unlocked it is not unlocked twice.
   *
   * @param arg Pointer to the @c std::unique_lock<std::mutex> that owns
   *            @c m_mutex.
   */
  static void cleanup_thunk_unlock(void *arg);

  template <class U> void pushImpl(U &&item);

  std::deque<T> m_queue{}; ///< The internal FIFO storage.
  std::mutex
      m_mutex{}; ///< Protects all accesses to @c m_queue and the counters.
  std::condition_variable
      m_empty_cond{}; ///< Signalled when the queue becomes empty.
  std::condition_variable
      m_not_empty_cond{};  ///< Signalled when an item is pushed.
  uint64_t m_push_count{}; ///< Number of items pushed (total inbound).
  uint64_t m_pop_count{};  ///< Number of items popped (total outbound).
}; // class Dmn_BlockingQueue_Mt

template <typename T> Dmn_BlockingQueue_Mt<T>::Dmn_BlockingQueue_Mt() {}

template <typename T>
Dmn_BlockingQueue_Mt<T>::Dmn_BlockingQueue_Mt(std::initializer_list<T> list)
    : Dmn_BlockingQueue_Mt{} {
  for (auto data : list) {
    this->push(data);
  }
}

template <typename T>
Dmn_BlockingQueue_Mt<T>::~Dmn_BlockingQueue_Mt() noexcept try {
  if (!isShutdown()) {
    shutdown();
  }
} catch (...) {
  // Destructors must be noexcept: swallow exceptions.
  return;
}

template <typename T>
void Dmn_BlockingQueue_Mt<T>::cleanup_thunk_inflight(void *arg) {
  auto *ticket_sp = static_cast<Inflight_Guard_Ticket *>(arg);

  (*ticket_sp).reset();
}

template <typename T>
void Dmn_BlockingQueue_Mt<T>::cleanup_thunk_unlock(void *arg) {
  auto *lock = static_cast<std::unique_lock<std::mutex> *>(arg);

  if (lock != nullptr && lock->owns_lock()) {
    lock->unlock();
  }
}

template <typename T> void Dmn_BlockingQueue_Mt<T>::notifyWaitForEmpty() {
  m_empty_cond.notify_all();
}

template <typename T>
auto Dmn_BlockingQueue_Mt<T>::isInflightGuardClosed() -> bool {
  // The guard tracks this queue's lifecycle, not an enclosing wrapper's.
  return Dmn_BlockingQueue<Dmn_BlockingQueue_Mt<T>, T>::isShutdown();
}

template <typename T> void Dmn_BlockingQueue_Mt<T>::pushCopy(const T &item) {
  pushImpl(item); // copy
}

template <typename T> void Dmn_BlockingQueue_Mt<T>::pushMove(T &&item) {
  pushImpl(std::move(item)); // move
}

/**
 * @brief Internal enqueue helper with perfect forwarding.
 *
 * @details
 * - For rvalues: moves into the deque (one construction).
 * - For lvalues: copies into the deque.
 *
 * If custom move-if-noexcept behaviour is needed for lvalues, keep that logic
 * in the public overloads (@c pushCopy / @c pushMove) before delegating here.
 *
 * @tparam U  Forwarding-reference type deduced from the call site.
 * @param item The item to enqueue (moved or copied depending on value
 * category).
 */
template <typename T>
template <class U>
void Dmn_BlockingQueue_Mt<T>::pushImpl(U &&item) {
  auto inflightTicket{this->enterInflightGate()};
  auto failure{std::exception_ptr{}};

  DMN_PROC_CLEANUP_PUSH(&Dmn_BlockingQueue_Mt<T>::cleanup_thunk_inflight,
                        &inflightTicket);

  try {
    std::unique_lock<std::mutex> lock(m_mutex);
    auto locked_failure{std::exception_ptr{}};

    DMN_PROC_CLEANUP_PUSH(&Dmn_BlockingQueue_Mt<T>::cleanup_thunk_unlock,
                          &lock);

    try {
      Dmn_Proc::testcancel();

      m_queue.emplace_back(std::forward<U>(item));
      ++m_push_count;

      lock.unlock();
    }
#if defined(__GLIBCXX__)
    catch (const __cxxabiv1::__forced_unwind &) {
      throw;
    }
#endif
    catch (...) {
      locked_failure = std::current_exception();
    }

    DMN_PROC_CLEANUP_POP(0);
    if (locked_failure) {
      std::rethrow_exception(locked_failure);
    }

    // Wake every waiter. pop() and pop(count) share this condition and use
    // different predicates. notify_one can wake a bulk waiter that still
    // needs more items; that waiter sleeps again and does not wake the
    // others, so a single-item pop can stay blocked while an item is queued.
    m_not_empty_cond.notify_all();
  }
#if defined(__GLIBCXX__)
  catch (const __cxxabiv1::__forced_unwind &) {
    throw;
  }
#endif
  catch (...) {
    failure = std::current_exception();
  }

  DMN_PROC_CLEANUP_POP(0);
  if (failure) {
    std::rethrow_exception(failure);
  }
}

template <typename T> void Dmn_BlockingQueue_Mt<T>::shutdown() {
  // Set the flag under m_mutex. pop() and waitForEmpty() check it under that
  // mutex before waiting. Setting it and notifying without the mutex loses
  // the wakeup if the waiter has already evaluated the predicate but has not
  // yet entered the wait. Those waiters register cleanup_thunk_unlock so a
  // Darwin cancellation cannot leave this mutex locked.
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    Dmn_BlockingQueue<Dmn_BlockingQueue_Mt<T>, T>::shutdown();
  }

  // 2. notify all the threads blocking waiting
  m_empty_cond.notify_all();
  m_not_empty_cond.notify_all();

  // 3. Wait for admitted in-flight tickets to leave. This queue has no epoch.
  this->waitForEmptyInflight();
}

template <typename T> auto Dmn_BlockingQueue_Mt<T>::waitForEmpty() -> uint64_t {
  uint64_t inbound_count{};

  std::unique_lock<std::mutex> lock(m_mutex);
  auto failure{std::exception_ptr{}};

  DMN_PROC_CLEANUP_PUSH(&Dmn_BlockingQueue_Mt<T>::cleanup_thunk_unlock, &lock);

  try {
    Dmn_Proc::testcancel();

    m_empty_cond.wait(lock, [this] {
      return m_queue.empty() || this->isInflightGuardClosed() ||
             this->abandonWaitForEmpty();
    });

    if (m_queue.empty()) {
      assert(m_pop_count == m_push_count);
    }
    inbound_count = m_pop_count;
  }
#if defined(__GLIBCXX__)
  catch (const __cxxabiv1::__forced_unwind &) {
    throw;
  }
#endif
  catch (...) {
    failure = std::current_exception();
  }

  DMN_PROC_CLEANUP_POP(0);
  if (failure) {
    std::rethrow_exception(failure);
  }

  return inbound_count;
}

template <typename T>
auto Dmn_BlockingQueue_Mt<T>::pop(size_t count,
                                  long timeout) -> std::vector<T> {
  std::vector<T> ret{};

  assert(count > 0);

  auto inflightTicket{this->enterInflightGate()};

  std::unique_lock<std::mutex> lock(m_mutex);
  auto failure{std::exception_ptr{}};

  DMN_PROC_CLEANUP_PUSH(&Dmn_BlockingQueue_Mt<T>::cleanup_thunk_unlock, &lock);
  DMN_PROC_CLEANUP_PUSH(&Dmn_BlockingQueue_Mt<T>::cleanup_thunk_inflight,
                        &inflightTicket);

  try {
    Dmn_Proc::testcancel();

    // A short queue still waits. The wait ends only for the full count,
    // shutdown, or a positive timeout. It does not end because one item
    // arrived.
    const auto enoughOrShutdown = [this, count] {
      return m_queue.size() >= count || this->isInflightGuardClosed();
    };

    if (timeout > 0) {
      m_not_empty_cond.wait_for(lock, std::chrono::microseconds(timeout),
                                enoughOrShutdown);
    } else {
      m_not_empty_cond.wait(lock, enoughOrShutdown);
    }

    // Three results, chosen here rather than by empty branches:
    // the full count, a partial batch left by timeout or shutdown, or none.
    const auto take = std::min(count, m_queue.size());
    ret.reserve(take);
    for (size_t n = 0; n < take; ++n) {
      ret.push_back(std::move_if_noexcept(m_queue.front()));
      m_queue.pop_front();
      ++m_pop_count;
    }

    // If queue became empty as a result of this pop, notify waitForEmpty()
    // waiters.
    bool empty{m_queue.empty()};
    lock.unlock();

    if (empty) {
      m_empty_cond.notify_all();
    } else {
      // Items remain. Wake every waiter. A bulk waiter that still needs
      // more than what remains must not consume the only wake.
      m_not_empty_cond.notify_all();
    }
  }
#if defined(__GLIBCXX__)
  catch (const __cxxabiv1::__forced_unwind &) {
    throw;
  }
#endif
  catch (...) {
    failure = std::current_exception();
  }

  DMN_PROC_CLEANUP_POP(0);
  DMN_PROC_CLEANUP_POP(0);
  if (failure) {
    std::rethrow_exception(failure);
  }

  return ret;
}

template <typename T>
auto Dmn_BlockingQueue_Mt<T>::popOptional(bool wait) -> std::optional<T> {
  std::unique_lock<std::mutex> lock(m_mutex);

  std::optional<T> ret{};

  auto inflightTicket{this->enterInflightGate()};
  auto failure{std::exception_ptr{}};

  DMN_PROC_CLEANUP_PUSH(&Dmn_BlockingQueue_Mt<T>::cleanup_thunk_unlock, &lock);
  DMN_PROC_CLEANUP_PUSH(&Dmn_BlockingQueue_Mt<T>::cleanup_thunk_inflight,
                        &inflightTicket);

  try {
    Dmn_Proc::testcancel();

    if (m_queue.empty()) {
      if (wait) {
        // Block until an item is available or shutdown is set. This wait is
        // a cancellation point. If the flag is already set when the wait
        // returns, leave any item queued during that wake.
        m_not_empty_cond.wait(lock, [this] {
          return !m_queue.empty() || this->isInflightGuardClosed();
        });

        if (!this->isInflightGuardClosed()) {
          ret = std::move_if_noexcept(m_queue.front());
          m_queue.pop_front();
          ++m_pop_count;
        }
      }
    } else {
      ret = std::move_if_noexcept(m_queue.front());
      m_queue.pop_front();
      ++m_pop_count;
    }

    bool empty{m_queue.empty()};

    lock.unlock();

    // Notify waiters waiting for the queue to become empty. If items
    // remain, wake every not-empty waiter so a bulk waiter cannot hide
    // that remainder from a single-item pop.
    if (empty) {
      m_empty_cond.notify_all();
    } else {
      m_not_empty_cond.notify_all();
    }
  }
#if defined(__GLIBCXX__)
  catch (const __cxxabiv1::__forced_unwind &) {
    throw;
  }
#endif
  catch (...) {
    failure = std::current_exception();
  }

  DMN_PROC_CLEANUP_POP(0);
  DMN_PROC_CLEANUP_POP(0);
  if (failure) {
    std::rethrow_exception(failure);
  }

  return ret;
} // method popOptional()

} // namespace dmn

#endif // DMN_BLOCKINGQUEUE_MT_HPP_
