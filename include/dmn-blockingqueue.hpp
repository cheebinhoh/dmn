/**
 * Copyright © 2025 - 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-blockingqueue.hpp
 * @brief Thread-safe FIFO blocking queue interface for passing items between
 * threads.
 *
 * Design pattern
 * --------------
 * - Degenerate Bridge : the blocking queue interface is abstracted from the
 *   underlying implementation (mutex lock or lock-free), this is not a
 *   full-fledged bridge as written in the Gang of Four, but a simplified
 *   version with a CRTP template where abstraction and implementation
 *   are in one hierarchy tree.
 *
 * Static polymorphism
 * -------------------
 * CRTP lets the final public methods call the concrete queue without a
 * second virtual hop. pop(), push(), and popNoWait() are final and
 * static_cast to the derived type. popOptional(), pushCopy(), and
 * pushMove() are still virtual hooks, so those calls can use the vtable
 * unless the compiler devirtualizes them.
 *
 * Move and copy behavior
 * ----------------------
 * - push(const T&): Accepts a const lvalue and enqueues it by copy. Passing
 *   a plain lvalue such as `push(item)` will bind to this overload and copy the
 *   item into the queue.
 *
 * - push(T&&): Accepts an rvalue and std::move's it into the queue. Neither
 *   queue uses move_if_noexcept on push. A throwing move can leave the
 *   caller's object moved-from. move_if_noexcept is used only when an item
 *   is taken out. To move from an lvalue, call push(std::move(item)).
 */

#ifndef DMN_BLOCKINGQUEUE_HPP_
#define DMN_BLOCKINGQUEUE_HPP_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace dmn {

/**
 * @brief Dmn_BlockingQueue is the top-level class for the abstraction and
 * implementation classes in the Bridge pattern, using CRTP to achieve static
 * polymorphism.
 *
 * @details
 * - The primitive hooks are still virtual: popOptional(), pushCopy(), and
 *   pushMove(). CRTP names the derived type, but a call through those hooks
 *   can still use the vtable.
 *
 * - The composite methods pop(), push(), and popNoWait() are final. They
 *   static_cast to the derived type and call those hooks.
 */
template <typename Derived, typename T> class Dmn_BlockingQueue {
public:
  virtual ~Dmn_BlockingQueue() = default;

  /**
   * @brief Remove and return the front item, waiting until an item is
   * available.
   *
   * @details
   * If the queue is empty, this call waits until an item is pushed or the
   * wait ends with no item. An empty result throws.
   *
   * The mutex queue returns an item it finds already queued, including
   * after shutdown. If it was waiting and the shutdown flag is already set
   * when that wait returns, it leaves a concurrently queued item in the
   * deque and this method throws. The lock-free queue throws after shutdown
   * nulls the tail, even if nodes remain linked from the head.
   *
   * @return The dequeued item.
   *
   * @throws std::runtime_error If the wait ends with no item. Shutdown is
   * the usual cause. See above for an item left behind.
   */
  virtual auto pop() -> T final;

  /**
   * @brief Remove and return up to @p count items, optionally waiting.
   *
   * @param count   Maximum number of items to pop.
   * @param timeout Optional timeout in microseconds. Both implementations
   * treat 0 as wait indefinitely. A positive timeout may return a partial
   * or empty vector. Shutdown of an already-admitted call does not throw
   * here. See the selected queue for whether remaining items are drained.
   * The lock-free spin budget is a constructor argument, not this timeout.
   * It applies only to an indefinite lock-free pop. A positive timeout
   * never parks on the lock-free tail. The mutex timeout measures only the
   * condition wait. The lock-free timeout is measured from the start of
   * the call and includes time spent taking items. A negative timeout is
   * not a supported contract. @p count must be greater than 0. That check
   * is an assert and disappears when NDEBUG is set.
   *
   * @return A vector containing the dequeued items (possibly fewer than @p
   * count, depending on availability and timeout semantics).
   */
  virtual auto pop(std::size_t count, long timeout = 0) -> std::vector<T>;

  /**
   * @brief Attempt to pop a single item without waiting.
   *
   * @return The dequeued item, or std::nullopt when no item can be taken.
   * The mutex queue returns nullopt only when empty, including after
   * shutdown. The lock-free queue also returns nullopt after shutdown nulls
   * the tail, even if nodes remain.
   */
  virtual auto popNoWait() -> std::optional<T> final;

  /**
   * @brief Copy and enqueue the const lvalue item into the tail of the queue.
   *
   * @param item The const lvalue item to be enqueued.
   */
  virtual void push(const T &item) final;

  /**
   * @brief Move an rvalue item into the tail of the queue.
   *
   * This is std::move, not move_if_noexcept. A throwing move can leave the
   * caller's object moved-from. move_if_noexcept is used only when taking
   * an item out.
   *
   * @param item The rvalue item to be enqueued.
   */
  virtual void push(T &&item) final;

  /**
   * @brief Flag the m_shutdown flag and shutdown the object to prevent further
   * use prior to initializing the teardown.
   */
  virtual void shutdown();

  /**
   * @brief Block until the concrete queue should stop waiting.
   *
   * The wait ends when that queue is empty, shutdown begins, or
   * abandonWaitForEmpty() is true. The count is defined by the
   * implementation. The mutex queue returns the pop count, which can be
   * less than the push count when items remain. The lock-free queue returns
   * the successful push count, which can include items not yet consumed.
   *
   * @return The implementation-defined cumulative count.
   */
  virtual auto waitForEmpty() -> std::uint64_t {
    return static_cast<Derived *>(this)->waitForEmpty();
  }

protected:
  /**
   * @brief Return @c true if the shutdown flag has been set on this queue.
   *
   * @return @c true when the queue has been shut down, @c false otherwise.
   */
  virtual auto isShutdown() -> bool {
    return m_shutdown_flag.test(std::memory_order_acquire);
  }

  /**
   * @brief Return @c true when @c waitForEmpty() should stop with items left.
   *
   * The default keeps waiting until the queue is empty or shut down. A wrapper
   * may override this to report a terminal failure without closing the queue.
   * The predicate must not take a lock that a concurrent @c push() may hold.
   */
  virtual auto abandonWaitForEmpty() -> bool { return false; }

  /**
   * @brief Wake threads blocked in @c waitForEmpty() so they recheck.
   *
   * Queues that poll @c abandonWaitForEmpty() may leave this as a no-op.
   */
  virtual void notifyWaitForEmpty() {}

  // The following virtual methods are implemented by the subclasses and
  // they form the concrete details for the methods called by clients.
  /**
   * @brief Remove and return the front item, optionally blocking until one is
   * available.
   *
   * Subclasses must implement this primitive.  The composite public methods
   * pop() and popNoWait() delegate here.
   *
   * @param wait If @c true, block until an item is available or the wait
   *             should end; otherwise return @c std::nullopt immediately
   *             when no item can be taken.
   * @return An @c optional containing the dequeued item, or @c std::nullopt.
   * The mutex queue returns an item it already sees queued, including after
   * shutdown. If it was waiting and the shutdown flag is already set when
   * the wait returns, it returns @c std::nullopt and leaves that item. The
   * lock-free queue returns @c std::nullopt after shutdown nulls the tail,
   * even if nodes remain, and also when @p wait is false and the queue is
   * empty.
   */
  virtual auto popOptional(bool wait) -> std::optional<T> {
    return static_cast<Derived *>(this)->popOptional(wait);
  }

  /**
   * @brief Enqueue a copy of @p item at the tail of the queue.
   *
   * Subclasses must implement this primitive.  The public push(const T&)
   * overload delegates here.
   *
   * @param item The item to copy into the queue.
   */
  virtual void pushCopy(const T &item) {
    static_cast<Derived *>(this)->pushCopy(item);
  }

  /**
   * @brief Enqueue @p item at the tail of the queue using move semantics.
   *
   * Subclasses must implement this primitive.  The public push(T&&) overload
   * delegates here.
   *
   * @param item The item to move into the queue.
   */
  virtual void pushMove(T &&item) {
    static_cast<Derived *>(this)->pushMove(std::move(item));
  }

private:
  std::atomic_flag m_shutdown_flag{}; ///< Flag set when shutdown() is called.
}; // class Dmn_BlockingQueue

template <typename Derived, typename T>
inline auto Dmn_BlockingQueue<Derived, T>::pop(std::size_t count,
                                               long timeout) -> std::vector<T> {
  return static_cast<Derived *>(this)->pop(count, timeout);
}

template <typename Derived, typename T>
inline auto Dmn_BlockingQueue<Derived, T>::pop() -> T {
  auto data{static_cast<Derived *>(this)->popOptional(true)};
  if (!data) {
    throw std::runtime_error("pop is interrupted, and return without data");
  }

  return std::move(*data);
}

template <typename Derived, typename T>
inline auto Dmn_BlockingQueue<Derived, T>::popNoWait() -> std::optional<T> {
  return static_cast<Derived *>(this)->popOptional(false);
}

template <typename Derived, typename T>
inline void Dmn_BlockingQueue<Derived, T>::push(const T &item) {
  static_cast<Derived *>(this)->pushCopy(item);
}

template <typename Derived, typename T>
inline void Dmn_BlockingQueue<Derived, T>::push(T &&item) {
  static_cast<Derived *>(this)->pushMove(std::move(item));
}

template <typename Derived, typename T>
inline void Dmn_BlockingQueue<Derived, T>::shutdown() {
  m_shutdown_flag.test_and_set(std::memory_order_release);
}

} // namespace dmn

#endif // DMN_BLOCKINGQUEUE_HPP_
