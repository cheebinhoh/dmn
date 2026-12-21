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
 * We use Curiously Recurring Template Pattern (CRTP) to achieve static
 * polymorphism that effectively offsets the runtime overhead of vtable
 * lookup by moving the function dispatch to compile time.
 *
 * Move and copy behavior
 * ----------------------
 * - push(const T&): Accepts a const lvalue and enqueues it by copy. Passing
 *   a plain lvalue such as `push(item)` will bind to this overload and copy the
 *   item into the queue.
 *
 * - push(T&&): Accepts an rvalue and enqueues it using move semantics when
 *   possible. Concrete implementations may employ strategies such as
 *   `std::move_if_noexcept`, which can fall back to copying for types with
 *   throwing move constructors. To move from an lvalue, call
 *   `push(std::move(item))` so that this rvalue overload is selected.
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
 * - There are a set of primitive methods to be overridden by concrete
 *   implementation subclasses. Those methods are protected virtual
 *   implementation hooks and are defined in this class with CRTP to achieve
 *   static polymorphism when calling subclass implementations. They correspond
 *   to methods in the implementation tree in the Bridge design pattern.
 *
 * - There are a set of composite methods that are marked as final and
 *   implemented in terms of primitive methods. These correspond to methods in
 *   the abstraction tree in the Bridge design pattern.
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
   * the call and includes time spent taking items.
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
   * @brief Enqueue an rvalue item into the tail of the queue via move
   * semantics.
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
   * @param wait If @c true, block until an item is available; otherwise return
   *             @c std::nullopt immediately when the queue is empty.
   * @return An @c optional containing the dequeued item, or @c std::nullopt if
   * the queue is empty (when @p wait is @c false) or shutdown while
   * waiting (when @p wait is @c true).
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
