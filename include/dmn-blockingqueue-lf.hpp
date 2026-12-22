/**
 * Copyright © 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-blockingqueue-lf.hpp
 * @brief Thread-safe FIFO blocking queue interface for passing items between
 * threads, it implements the Michael-Scott lock-free queue algorithm.
 *
 * @details
 * This header provides dmn::Dmn_BlockingQueue_Lf, a thread-safe FIFO queue
 * that:
 * - it supports multiple concurrent producers and consumers (MPMC).
 * - the FIFO CAS path is lock-free and takes no mutex. An empty pop is not
 *   lock-free progress: it yields, or parks after the spin budget.
 * - an empty pop spins on the tail. It calls m_tail.wait() only after the
 *   constructor spin budget, and only when the pop has no deadline.
 * - it uses an epoch-based reclamation mechanism (via @ref
 *   dmn::Dmn_Inflight_Guard) to safely reclaim removed nodes without
 *   use-after-free.
 *
 * Blocking model
 * --------------
 * Push and pop take no mutex and start no helper thread. The constructor
 * argument spinBeforeWaitUs is the busy-spin budget in microseconds. 0, the
 * default, means never call m_tail.wait(). The empty pop loads the tail and
 * yields until push or shutdown stores a different pointer. A positive value
 * is a cap, not an exact sleep: the pop spins until that many microseconds
 * pass or the tail changes, then an indefinite pop calls m_tail.wait() on the
 * tail it observed.
 *
 * push() and shutdown() store a new tail and then call m_tail.notify_all().
 * On this libstdc++, atomic::wait returns only when that waited value
 * changes. A notify that leaves the tail unchanged does not finish the wait.
 * wait() may also return spuriously. The pop checks the tail again.
 *
 * A positive-timeout pop(count, timeout) does not park. C++23 atomic::wait
 * has no deadline, and the deadline must not store into the tail. That pop
 * keeps spinning until count items are taken, shutdown begins, or the
 * timeout ends. The deadline is measured from the start of the call, so
 * time spent taking items counts against it. That is not the mutex queue's
 * condition-wait-only timeout. The spin budget does not shorten it.
 *
 * atomic::wait is not a POSIX cancellation point. testcancel() runs during
 * the spin, before the wait, and after the wait returns. A cancel requested
 * during the wait is delivered when push, shutdown, or a spurious wake
 * brings the wait back. It is not delivered while the wait is still blocked.
 * Default 0 never enters that wait, so cancel stays prompt. shutdown()
 * stores a null tail before it waits for the in-flight ticket, so teardown
 * still unblocks a pop that did park.
 *
 * Shutdown behavior
 * -----------------
 * Destruction triggers shutdown. shutdown() sets the flag, stores nullptr in
 * the tail, notifies a pop blocked in m_tail.wait(), and waits for admitted
 * in-flight calls to leave. A spinning pop sees the null tail on its next
 * load.
 *
 * After the tail is detached:
 * - push() throws.
 * - pop() throws when popOptional() returns no item. A null tail makes that
 *   happen even if nodes are still linked from the head. Those nodes are not
 *   drained.
 * - popNoWait() returns empty for the same reason.
 * - pop(count, timeout) does not throw merely because shutdown began. It
 *   returns items it already took, or an empty vector.
 *
 * @note Memory reclamation is integrated with the inflight-guard interface;
 * callers do not need to manage hazard pointers/epochs directly.
 */

#ifndef DMN_BLOCKINGQUEUE_LF_HPP_
#define DMN_BLOCKINGQUEUE_LF_HPP_

#include "dmn-blockingqueue.hpp"

#include "dmn-inflight-guard.hpp"
#include "dmn-proc.hpp"
#include "dmn-util.hpp"

#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <exception>
#include <initializer_list>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

// libstdc++ uses forced unwind for pthread cancellation; never intercept it as
// an ordinary exception.
#if defined(__GLIBCXX__)
#include <cxxabi.h>
#endif

namespace dmn {

/**
 * @brief Lock-Free Thread-safe FIFO queue.
 *
 * Template parameter T is the stored item type.
 */
template <typename T = std::string>
class Dmn_BlockingQueue_Lf
    : public Dmn_BlockingQueue<Dmn_BlockingQueue_Lf<T>, T>,
      private Dmn_Inflight_Guard<uint64_t> {
  friend class Dmn_BlockingQueue<Dmn_BlockingQueue_Lf<T>, T>;

  using Inflight_Guard_Ticket =
      std::unique_ptr<Dmn_Inflight_Guard<uint64_t>::Ticket>;

  /**
   * @name Epoch-based reclamation (implementation notes)
   *
   * @rationale
   * Popped nodes cannot be immediately deleted because other threads may still
   * be reading pointers obtained during concurrent operations, since queue
   * operations are lock-free. This implementation uses an epoch-based scheme
   * coordinated by @ref dmn::Dmn_Inflight_Guard to achieve hazard-free node
   * reclamation:
   *
   * - Each push/pop enters an in-flight region and is assigned an epoch index.
   * - Removed nodes are placed onto a per-epoch retired list (not deleted yet).
   * - A retired list is freed only when its bucket's in-flight count is zero
   *   and that bucket is not the current global epoch.
   *
   * The mapping from a monotonically increasing epoch id to a bounded number of
   * epoch buckets (referenced by epoch index) is controlled by:
   * - @ref s_epochTimeScale: how frequently the global epoch advances as a
   *   function of total in-flight API calls.
   * - @ref s_epochIdScale: how many consecutive epoch ids map to the same
   *   bucket (coarser grouping reduces churn).
   * - @ref s_epochDataSize: number of buckets (upper bound on parked retired
   *   lists).
   *
   * This bounded-bucket design prevents unbounded growth of deferred nodes
   * while still allowing safe reclamation under concurrency.
   *
   * @details
   * The following parameters control epoch-based reclamation logic for the pop
   * out node with Dmn_Inflight_Guard. Each pop or push call is guarded by
   * Dmn_Inflight_Guard.
   *
   * The queue maintains global epoch data in m_epochData which contains
   * the epoch id and the number of in-flight API calls. Instead of using
   * system time (which will be a hot path) as last time point, we use the
   * number of API calls as timepoint reference, if the number of API call is
   * s_epochTimeScale difference from the last value in m_epochData's
   * m_in_flight_total, both the m_in_flight_total and m_id are moved forward
   * (aka the epoch is moved).
   *
   * Each Dmn_Inflight_Guard entered will derive the value (which is served
   * as epochIndex) based on current m_epochData.m_id, and each m_id is grouped
   * by s_epochIdScale, for example if s_epochIdScale is 2, then m_id 0, 1 is
   * one group, 2, 3 is another group, then the (m_id / s_epochIdScale) is
   * modular divided by s_epochDataSize, i.e. (m_id / s_epochIdScale) %
   * s_epochDataSize, and the value is an epochIndex in the API call's
   * Dmn_Inflight_Guard that will be used to reference to the entry in the
   * queue's global m_epochReclaimNode and m_epochInFlightCount.
   *
   * The m_epochReclaimNode maintains a list of retired nodes parked under
   * the epoch and waiting to be deleted when the number of in-flight API calls
   * assigned to the epoch is zero and the epoch is no longer the active global
   * epoch.
   *
   * Note that the m_epochData.m_id is a running counter, but multiple
   * consecutive m_id will be derived into a same epochIndex that is used to
   * reference the entry in the m_epochReclaimNode and m_epochInFlightCount.
   *
   * Such design allows us to have configuration in time (s_epochTimeScale) and
   * space (s_epochIdScale) when deriving the epochIndex where multiple calls in
   * short proximity in time are same epoch, but uses the space factor to make
   * sure that we do not have a large number of retired nodes waiting to be
   * freed.
   */
  static constexpr uint64_t s_epochTimeScale{
      500}; ///< API-call interval between epoch advances.
  static constexpr uint64_t s_epochIdScale{
      2}; ///< Consecutive epoch IDs mapped to a single bucket.
  static constexpr uint32_t s_epochDataSize{
      50}; ///< Number of epoch reclamation buckets.

  /**
   * @brief Atomically updated epoch metadata.
   *
   * alignas(16) matches the two 8-byte counters so the atomic can be
   * lock-free. It is not cache-line padding.
   */
  struct alignas(16) EpochData {
    uint64_t m_in_flight_total{}; ///< Global in-flight API-call count when the
                                  ///< current epoch started.
    uint64_t m_id{}; ///< Monotonically increasing epoch identifier.
  };

  /**
   * @brief Internal linked-list node holding a stored item.
   */
  struct Node {
    T m_data{};                          ///< The stored queue element.
    std::atomic<Node *> m_next{nullptr}; ///< Next node in the live queue chain.
    std::atomic<Node *> m_retired_next{
        nullptr}; ///< Next node in the epoch retired list.
  };

public:
  using Dmn_BlockingQueue<Dmn_BlockingQueue_Lf<T>, T>::isShutdown;
  using Dmn_BlockingQueue<Dmn_BlockingQueue_Lf<T>, T>::pop;
  using Dmn_BlockingQueue<Dmn_BlockingQueue_Lf<T>, T>::push;

  /**
   * @brief Construct an empty queue.
   *
   * @param spinBeforeWaitUs Microseconds an empty indefinite pop may spin
   * before m_tail.wait(). 0, the default, never parks: the pop keeps
   * spinning. 1 means spin for up to 1 microsecond, then park. The value is
   * a cap. It is not an exact sleep. A negative value fails an assert.
   * Pass it in parentheses. Braces select the initializer-list constructor
   * when T can be constructed from a long. This is not an argument of pop();
   * the mutex queue has no equivalent.
   */
  explicit Dmn_BlockingQueue_Lf(long spinBeforeWaitUs = 0);

  /**
   * @brief Construct and populate the queue from an initializer list.
   *
   * Each element is copied through push(). That takes the same in-flight
   * ticket as a later push. Construction is still single-threaded, but the
   * gate is not skipped, so a later change that publishes this before the
   * loop finishes does not need a special path.
   *
   * @param spinBeforeWaitUs Same contract as the empty constructor. 0 never
   * parks.
   */
  Dmn_BlockingQueue_Lf(std::initializer_list<T> list,
                       long spinBeforeWaitUs = 0);

  /**
   * @brief Destroy the queue; triggers shutdown and reclaims all nodes.
   */
  virtual ~Dmn_BlockingQueue_Lf() noexcept;

  Dmn_BlockingQueue_Lf(const Dmn_BlockingQueue_Lf<T> &obj) = delete;
  Dmn_BlockingQueue_Lf<T> &
  operator=(const Dmn_BlockingQueue_Lf<T> &obj) = delete;
  Dmn_BlockingQueue_Lf(Dmn_BlockingQueue_Lf<T> &&obj) = delete;
  Dmn_BlockingQueue_Lf<T> &operator=(Dmn_BlockingQueue_Lf<T> &&obj) = delete;

  /**
   * @brief Pop up to @p count items, optionally bounded by a timeout.
   *
   * @details
   * Semantics:
   * - @p count must be > 0 (asserted).
   * - If @p timeout == 0, this call keeps attempting to dequeue until exactly
   *   @p count items have been returned, or until shutdown begins.
   * - If @p timeout > 0, this call keeps attempting to dequeue until either:
   *   - @p count items have been collected, or
   *   - the timeout duration (in microseconds) elapses, or
   *   - shutdown begins.
   *
   * If the timeout elapses (or shutdown begins) and at least one item was
   * dequeued, the returned vector contains the items obtained so far.
   *
   * If no item was dequeued before timeout/shutdown, the returned vector is
   * empty.
   *
   * An empty indefinite call (timeout == 0) uses blockUntilTailChanges().
   * That spins, then parks on m_tail only when the constructor budget is
   * positive. A positive timeout does not use that budget and does not
   * park: atomic::wait has no deadline. The budget does not shorten the
   * timeout. A positive timeout is measured from the start of the call and
   * includes time spent taking items.
   *
   * @warning The returned items are not guaranteed to be consecutive relative
   * to other concurrent consumers. This function only returns items
   * successfully dequeued by the calling thread.
   *
   * @param count   Maximum number of items to return (must be > 0).
   * @param timeout Timeout in microseconds. 0 means wait indefinitely.
   *
   * @return Vector of dequeued items (size in [0, count]).
   */
  virtual auto pop(size_t count, long timeout = 0) -> std::vector<T> override;

  /**
   * @brief Stop admission and wait for calls that already entered.
   *
   * Sets the shutdown flag, stores nullptr in the tail, and waits for
   * admitted in-flight tickets to leave. A spinning pop sees the null tail
   * on its next load. notify_all() wakes a pop that already parked in
   * m_tail.wait() after a positive spin budget. A single-item pop woken
   * that way returns no item. A bulk pop returns items it already took.
   *
   * A later pop() throws. A later pop(count, timeout) returns what it
   * already took, or an empty vector. Nodes still linked from the head are
   * not drained. The destructor frees them.
   */
  virtual void shutdown() override;

  /**
   * @brief Busy-wait until the queue is empty, shutdown begins, or
   * abandonWaitForEmpty() is true.
   *
   * @details
   * This method waits until the outstanding-item count reaches zero. It may
   * run concurrently with consumers. It also returns when shutdown begins or
   * abandonWaitForEmpty() is true, even if items remain. The return is the
   * successful push count, not the number consumed. Producers must be stopped
   * before calling this method and kept stopped until it returns; otherwise a
   * producer may enqueue after the zero observation.
   *
   * The in-flight ticket protects this call from teardown and the item count
   * avoids reading queue nodes that may be reclaimed by the epoch mechanism.
   *
   * @return Total number of successful pushes observed by this queue since
   * construction.
   */
  virtual auto waitForEmpty() -> uint64_t override;

protected:
  /**
   * @brief Wrapper to internal popOptional() that requires inflight guard
   * object.
   */
  virtual auto popOptional(bool wait) -> std::optional<T> override;

  /**
   * @brief Pop the head data, and wait for it if empty and wait is true.
   *
   * @param wait True will block the caller if the queue is empty.
   * @param inflightTicket The inflight ticket that keeps track of epochIndex
   * for epoch to store deleted node.
   *
   * @return An optional containing the data from the head of the queue, or
   * std::nullopt if the queue is empty and wait is false, or if shutdown
   * has stored nullptr in the tail. A null tail returns nullopt even when
   * wait is true and nodes remain linked from the head.
   */
  virtual auto
  popOptional(bool wait,
              const Inflight_Guard_Ticket &inflightTicket) -> std::optional<T>;

  /**
   * @brief Wrapper call to pushImpl to copy and enqueue the item into the
   * queue.
   *
   * @param item The item to be enqueued.
   *
   * @throws std::runtime_error if the queue is shutting down when the push
   * operation is attempted.
   */
  void pushCopy(const T &item) override;

  /**
   * @brief Wrapper call to pushImpl to move and enqueue the item into the
   * queue.
   *
   * @param item The item to be enqueued.
   *
   * @throws std::runtime_error if the queue is shutting down when the push
   * operation is attempted.
   */
  void pushMove(T &&item) override;

  /**
   * @brief Push the item into the tail of the queue (move or copy semantics).
   *
   * @param item The item to be pushed into tail of the queue
   */
  template <class U> void pushImpl(U &&item);

  /**
   * Delegation methods that integrate the queue into the @c Dmn_Inflight_Guard
   * interface.  These override the corresponding virtual methods of
   * @c Dmn_Inflight_Guard<uint64_t> to implement epoch-based reclamation.
   */
  virtual auto enterInflightGuardFnc() -> uint64_t override;
  virtual auto isInflightGuardClosed() -> bool override;
  virtual void leaveInflightGuardFnc(const uint64_t &) noexcept override;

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
   * @brief Spin, and maybe park, until @c m_tail is no longer @p observed.
   *
   * Used only by an indefinite pop. A positive timeout does not call this.
   * spinBeforeWaitUs == 0 spins and yields until the tail changes. A positive
   * budget spins until that cap, then calls m_tail.wait() if the tail is
   * still @p observed. Do not call this with a null @p observed: shutdown
   * leaves the tail null, so that wait would not return.
   */
  void blockUntilTailChanges(Node *observed);

  /**
   * @brief Derive the epoch index (base of epoch id) to reference into queue's
   * epoch blocks.
   *
   * @param epochId The epoch id
   *
   * @return The derived epoch index into queue's epoch blocks.
   */
  static uint64_t calc_epoch_index(uint64_t epochId);

  /**
   * @brief Free the chain of nodes based on templatized next field, and
   * return total number of nodes freed.
   *
   * @param head Pointer to chain of nodes to be freed.
   *
   * @return Total number of nodes freed.
   */
  template <std::atomic<Node *> Node::*NextField>
  static auto freeNodeChain(Node *head) -> uint64_t {
    uint64_t count{0};

    while (head != nullptr) {
      Node *next = (head->*NextField).load(std::memory_order_relaxed);

      delete head;

      head = next;
      ++count;
    }

    return count;
  }

  /**
   * @brief Free all nodes in a forward-linked list via @c m_next pointers.
   *
   * @param head Pointer to the first node in the chain to free.
   * @return Number of nodes freed.
   */
  auto freeNodeList(Node *head) -> uint64_t;

  /**
   * @brief Free all nodes in a retired-node list linked via
   *        @c m_retired_next pointers.
   *
   * @param head Pointer to the first node in the retired chain to free.
   * @return Number of nodes freed.
   */
  auto freeRetiredNodeList(Node *head) -> uint64_t;

  /**
   * @brief Defer deletion of @p node by placing it on the epoch's retired
   * list; the node is freed when the epoch's in-flight count reaches
   * zero.
   *
   * @param epochIndex Index of the epoch bucket to which @p node is retired.
   * @param node       Pointer to the node to retire.
   */
  void retireNode(uint64_t epochIndex, Node *node);

  std::atomic<Node *>
      m_head{}; ///< Head of the FIFO linked list (dummy sentinel node).
  std::atomic<Node *>
      m_tail{}; ///< Tail of the FIFO linked list (last pushed node).
  // 0 never parks. A positive value is the indefinite-pop spin cap in
  // microseconds, then m_tail.wait(). Not a lock.
  long m_spinBeforeWaitUs{0};

  std::atomic<std::uint64_t>
      m_total_push_count{}; ///< Monotonically increasing push counter.
  std::atomic<std::uint64_t>
      m_outstanding_item_count{}; ///< Published or in-progress enqueues not yet
                                  ///< removed by a consumer.

  std::atomic<EpochData>
      m_epochData{}; ///< Current global epoch identifier and in-flight total.
  std::array<std::atomic<uint64_t>, s_epochDataSize>
      m_epochInFlightCount{}; ///< Per-epoch in-flight call counts.
  std::array<std::atomic<Node *>, s_epochDataSize>
      m_epochReclaimNode{}; ///< Per-epoch lists of retired nodes awaiting
                            ///< reclamation.

  std::atomic<std::uint64_t> m_in_flight_total{
      0}; ///< Admissions through enterInflightGuardFnc(), including push,
          ///< pop, and waitForEmpty(). Used to advance the epoch.
}; // class Dmn_BlockingQueue_Lf

template <typename T>
Dmn_BlockingQueue_Lf<T>::Dmn_BlockingQueue_Lf(long spinBeforeWaitUs)
    : m_spinBeforeWaitUs{spinBeforeWaitUs} {
  assert(spinBeforeWaitUs >= 0);
  EpochData ep{.m_in_flight_total = 0, .m_id = 0};
  m_epochData.store(ep);

  for (uint64_t i = 0; i < s_epochDataSize; i++) {
    m_epochReclaimNode[i].store(nullptr);
    m_epochInFlightCount[i].store(0);
  }

  auto dummy{new Node};

  m_head.store(dummy);
  m_tail.store(dummy);
}

template <typename T>
Dmn_BlockingQueue_Lf<T>::Dmn_BlockingQueue_Lf(std::initializer_list<T> list,
                                              long spinBeforeWaitUs)
    : Dmn_BlockingQueue_Lf(spinBeforeWaitUs) {
  for (const auto &data : list) {
    this->push(data);
  }
}

template <typename T>
Dmn_BlockingQueue_Lf<T>::~Dmn_BlockingQueue_Lf() noexcept try {
  if (!isShutdown()) {
    shutdown();
  }

  Node *ptr = m_head.load(std::memory_order_acquire);
  freeNodeList(ptr);

  auto ep{m_epochData.load(std::memory_order_acquire)};
  // The invariant below disappears when NDEBUG removes assert().
  [[maybe_unused]] auto globalEpochIndex = calc_epoch_index(ep.m_id);

  uint64_t index{};
  for (auto &epRN : m_epochReclaimNode) {
    Node *head = epRN.load(std::memory_order_acquire);

    assert(index == globalEpochIndex || nullptr == head);
    freeRetiredNodeList(head);

    index++;
  }
} catch (...) {
  // Destructors must be noexcept: swallow exceptions.
  return;
}

template <typename T>
auto Dmn_BlockingQueue_Lf<T>::calc_epoch_index(uint64_t epochId) -> uint64_t {
  return (epochId / s_epochIdScale) % s_epochDataSize;
}

template <typename T>
void Dmn_BlockingQueue_Lf<T>::cleanup_thunk_inflight(void *arg) {
  auto *ticket_sp = static_cast<Inflight_Guard_Ticket *>(arg);

  (*ticket_sp).reset();
}

template <typename T>
auto dmn::Dmn_BlockingQueue_Lf<T>::freeNodeList(Node *head) -> uint64_t {
  return freeNodeChain<&Node::m_next>(head);
}

template <typename T>
auto dmn::Dmn_BlockingQueue_Lf<T>::freeRetiredNodeList(Node *head) -> uint64_t {
  return freeNodeChain<&Node::m_retired_next>(head);
}

template <typename T>
void Dmn_BlockingQueue_Lf<T>::blockUntilTailChanges(Node *observed) {
  if (m_spinBeforeWaitUs > 0) {
    const auto spinEnd{std::chrono::high_resolution_clock::now() +
                       std::chrono::microseconds(m_spinBeforeWaitUs)};
    while (observed == m_tail.load(std::memory_order_acquire) &&
           std::chrono::high_resolution_clock::now() < spinEnd) {
      dmn::Dmn_Proc::testcancel();
      dmn::Dmn_Proc::yield();
    }

    if (observed != m_tail.load(std::memory_order_acquire)) {
      return;
    }

    // The cap elapsed and the tail is unchanged. Park. push() and
    // shutdown() store a different pointer, which is what finishes this
    // wait. testcancel() does not run while the wait is blocked.
    dmn::Dmn_Proc::testcancel();
    m_tail.wait(observed, std::memory_order_acquire);
    dmn::Dmn_Proc::testcancel();

    return;
  }

  // Default 0: never park. yield() is a voluntary context switch so this
  // core is not held for the whole wait. testcancel() stays reachable.
  while (observed == m_tail.load(std::memory_order_acquire)) {
    dmn::Dmn_Proc::testcancel();
    dmn::Dmn_Proc::yield();
  }
}

template <typename T>
auto Dmn_BlockingQueue_Lf<T>::pop(size_t count,
                                  long timeout) -> std::vector<T> {
  assert(count > 0);

  auto inflightTicket{this->enterInflightGate()};

  std::vector<T> res{};

  auto end{std::chrono::high_resolution_clock::now() +
           std::chrono::microseconds(timeout)};
  // Defer ordinary exceptions until the pthread cleanup scope is closed.
  auto failure{std::exception_ptr{}};

  DMN_PROC_CLEANUP_PUSH(&Dmn_BlockingQueue_Lf<T>::cleanup_thunk_inflight,
                        &inflightTicket);

  try {
    do {
      auto data{popOptional(false, inflightTicket)};
      if (data) {
        res.push_back(std::move_if_noexcept(*data));

        continue;
      }

      // No item: the tail is null, or the queue is empty. A null tail stays
      // null. Do not park on it. Shutdown returns what was already taken.
      Node *observed{m_tail.load(std::memory_order_acquire)};
      if (nullptr == observed || isShutdown()) {
        break;
      }

      if (timeout > 0 && std::chrono::high_resolution_clock::now() >= end) {
        break;
      }

      if (0 == timeout) {
        blockUntilTailChanges(observed);

        continue;
      }

      // A positive timeout has a deadline. m_tail.wait() does not. Keep
      // spinning so the timeout still ends the pop. The spin budget does
      // not apply here and does not shorten this deadline.
      dmn::Dmn_Proc::testcancel();
      dmn::Dmn_Proc::yield();
    } while ((!isShutdown()) && res.size() < count &&
             (0 == timeout || std::chrono::high_resolution_clock::now() < end));
  }
#if defined(__GLIBCXX__)
  // Let cancellation unwind; ordinary exceptions are saved until the cleanup
  // handler is popped below.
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

  return res;
}

template <typename T>
auto Dmn_BlockingQueue_Lf<T>::popOptional(bool wait) -> std::optional<T> {
  std::optional<T> data{};

  auto inflightTicket{this->enterInflightGate()};
  // Defer ordinary exceptions until the pthread cleanup scope is closed.
  auto failure{std::exception_ptr{}};

  DMN_PROC_CLEANUP_PUSH(&Dmn_BlockingQueue_Lf<T>::cleanup_thunk_inflight,
                        &inflightTicket);

  try {
    data = popOptional(wait, inflightTicket);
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

  return data;
}

template <typename T>
auto Dmn_BlockingQueue_Lf<T>::popOptional(
    bool wait,
    const Inflight_Guard_Ticket &inflightTicket) -> std::optional<T> {
  std::optional<T> res{};

  do {
    Node *last = m_tail.load(std::memory_order_acquire);
    if (nullptr == last) {
      break;
    }

    Node *first = m_head.load(std::memory_order_acquire);
    Node *next = first->m_next.load(std::memory_order_acquire);

    if (first == m_head.load(std::memory_order_acquire)) {
      if (first == last) {
        if (next == nullptr) {
          if (!wait) {
            break;
          }

          // Empty: the tail still names the dummy head. Spin, then park only
          // when the constructor budget is positive. A later loop sees a
          // changed tail, including a null tail from shutdown.
          blockUntilTailChanges(last);

          continue;
        }

        m_tail.compare_exchange_strong(
            last, next, std::memory_order_release,
            std::memory_order_relaxed); // Help move tail
      } else {
        if (m_head.compare_exchange_weak(first, next, std::memory_order_acq_rel,
                                         std::memory_order_acquire)) {
          // Retire the old dummy before extracting T, which may throw.
          retireNode(inflightTicket->getValue(), first);

          // The head update dequeued one item; record it before extracting T.
          m_outstanding_item_count.fetch_sub(1, std::memory_order_acq_rel);
          res = std::move_if_noexcept(next->m_data);

          break;
        }
      }
    }
  } while (true);

  return res;
}

template <typename T> void Dmn_BlockingQueue_Lf<T>::pushCopy(const T &item) {
  auto inflightTicket{this->enterInflightGate()};
  // Defer ordinary exceptions until the pthread cleanup scope is closed.
  auto failure{std::exception_ptr{}};

  DMN_PROC_CLEANUP_PUSH(&Dmn_BlockingQueue_Lf<T>::cleanup_thunk_inflight,
                        &inflightTicket);

  try {
    pushImpl(item); // copy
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

template <typename T> void Dmn_BlockingQueue_Lf<T>::pushMove(T &&item) {
  auto inflightTicket{this->enterInflightGate()};
  // Defer ordinary exceptions until the pthread cleanup scope is closed.
  auto failure{std::exception_ptr{}};

  DMN_PROC_CLEANUP_PUSH(&Dmn_BlockingQueue_Lf<T>::cleanup_thunk_inflight,
                        &inflightTicket);

  try {
    pushImpl(std::move(item)); // move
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

template <typename T>
template <class U>
void Dmn_BlockingQueue_Lf<T>::pushImpl(U &&item) {
  // Keep ownership local until the node is linked into the shared queue.
  auto newNode{std::make_unique<Node>()};

  newNode->m_data = std::forward<U>(item);

  // Include this enqueue before publication so a concurrent drain cannot
  // mistake an in-progress push for an empty queue.
  m_outstanding_item_count.fetch_add(1, std::memory_order_acq_rel);

  auto *newNodeRaw = newNode.get();
  Node *last{};
  Node *next{};

  do {
    last = m_tail.load(std::memory_order_acquire);
    if (nullptr == last) {
      // Shutdown rejected publication; undo the pending-enqueue count.
      m_outstanding_item_count.fetch_sub(1, std::memory_order_acq_rel);

      throw std::runtime_error(
          "Dmn_BlockingQueue_Lf: push attempted on shutdown queue");
    }

    next = last->m_next.load(std::memory_order_acquire);

    if (last ==
        m_tail.load(
            std::memory_order_acquire)) { // Are tail and next consistent?
      if (next == nullptr) {
        // Release: ensures newNode->m_data is visible to any consumer that
        // acquires this m_next pointer (publish-subscribe ordering).
        if (last->m_next.compare_exchange_strong(next, newNodeRaw,
                                                 std::memory_order_release,
                                                 std::memory_order_relaxed)) {
          // Ownership transfers to the queue only after successful linking.
          newNode.release();
          break;
        }
      } else {
        // Help advance the tail past a lagging pointer; release so that
        // readers of m_tail see the node's data via the earlier m_next publish.
        m_tail.compare_exchange_strong(last, next, std::memory_order_release,
                                       std::memory_order_relaxed);
      }
    }
  } while (true);

  // Release: publishes the newly linked node so consumers see it via m_tail.
  m_tail.compare_exchange_strong(last, newNodeRaw, std::memory_order_release,
                                 std::memory_order_relaxed);
  // The store above changes the value an indefinite pop may be waiting on.
  // notify_all() wakes that park. A default-0 spin sees the new tail on its
  // next load and does not need the notify.
  m_tail.notify_all();

  // Relaxed: m_total_push_count is an exact counter (used by waitForEmpty());
  // we only require atomicity for the increment, not additional ordering.
  m_total_push_count.fetch_add(1, std::memory_order_relaxed);
}

template <typename T> auto Dmn_BlockingQueue_Lf<T>::waitForEmpty() -> uint64_t {
  Inflight_Guard_Ticket inflightTicket{};
  try {
    inflightTicket = this->enterInflightGate();
  } catch (const std::runtime_error &) {
    if (isShutdown()) {
      return m_total_push_count.load(std::memory_order_acquire);
    }

    throw;
  }

  DMN_PROC_CLEANUP_PUSH(&Dmn_BlockingQueue_Lf<T>::cleanup_thunk_inflight,
                        &inflightTicket);

  while (m_outstanding_item_count.load(std::memory_order_acquire) > 0 &&
         !isShutdown() && !this->abandonWaitForEmpty()) {
    dmn::Dmn_Proc::testcancel();
    dmn::Dmn_Proc::yield();
  }

  DMN_PROC_CLEANUP_POP(0);

  return m_total_push_count.load(std::memory_order_acquire);
}

template <typename T>
void Dmn_BlockingQueue_Lf<T>::retireNode(uint64_t epochIndex, Node *node) {
  assert(epochIndex < s_epochDataSize);

  do {
    auto first{m_epochReclaimNode[epochIndex].load(std::memory_order_acquire)};

    // Relaxed: the subsequent CAS (release) will order this store.
    node->m_retired_next.store(first, std::memory_order_relaxed);

    if (!m_epochReclaimNode[epochIndex].compare_exchange_strong(
            first, node, std::memory_order_acq_rel,
            std::memory_order_acquire)) {
      continue;
    }

    break;
  } while (true);
}

template <typename T> void Dmn_BlockingQueue_Lf<T>::shutdown() {
  // 1. set shutdown flag
  Dmn_BlockingQueue<Dmn_BlockingQueue_Lf<T>, T>::shutdown();

  // 2. Detach the tail. Release synchronizes with acquire loads in
  //    pushImpl() and popOptional(). A null tail rejects a later push and
  //    makes a later pop return no item, even if nodes remain on the head.
  //    notify_all() wakes a pop that parked in m_tail.wait() after a
  //    positive spin budget. A spinning pop sees the null pointer on its
  //    next load and does not need the notify.
  m_tail.store(nullptr, std::memory_order_release);
  m_tail.notify_all();

  // 3. Wait for admitted in-flight tickets to leave. This is not the
  //    reclamation epoch.
  this->waitForEmptyInflight();
}

template <typename T>
auto Dmn_BlockingQueue_Lf<T>::enterInflightGuardFnc() -> uint64_t {
  uint64_t epochIndex{0};
  auto total{m_in_flight_total.fetch_add(1, std::memory_order_acq_rel)};

  do {
    auto ep{m_epochData.load(std::memory_order_acquire)};
    if ((total - ep.m_in_flight_total) >= s_epochTimeScale ||
        total < ep.m_in_flight_total) {
      EpochData epNew{.m_in_flight_total = total, .m_id = ep.m_id + 1};

      if (!m_epochData.compare_exchange_strong(ep, epNew,
                                               std::memory_order_acq_rel,
                                               std::memory_order_acquire)) {
        continue;
      }

      epochIndex = calc_epoch_index(epNew.m_id);

      uint64_t index{0};
      while (index < s_epochDataSize) {
        if (epochIndex != index) {
          auto count{
              m_epochInFlightCount[index].load(std::memory_order_acquire)};

          if (0 == count) {
            auto ptr{m_epochReclaimNode[index].load(std::memory_order_acquire)};
            if (nullptr != ptr) {
              if (!m_epochReclaimNode[index].compare_exchange_strong(
                      ptr, nullptr, std::memory_order_acq_rel,
                      std::memory_order_acquire)) {
                continue;
              }

              freeRetiredNodeList(ptr);
            }
          }
        }

        index++;
      }
    } else {
      epochIndex = calc_epoch_index(ep.m_id);
    }

    // acq_rel: acquire prevents subsequent operations in this critical
    // section from being reordered before we register this "in-flight"
    // entry; release pairs with decrements on the same counter so that
    // all work done under this guard happens-before leaving the epoch.
    m_epochInFlightCount[epochIndex].fetch_add(1, std::memory_order_acq_rel);

    break;
  } while (true);

  return epochIndex;
}

template <typename T>
auto Dmn_BlockingQueue_Lf<T>::isInflightGuardClosed() -> bool {
  // The guard tracks this queue's lifecycle, not an enclosing wrapper's.
  return Dmn_BlockingQueue<Dmn_BlockingQueue_Lf<T>, T>::isShutdown();
}

template <typename T>
void Dmn_BlockingQueue_Lf<T>::leaveInflightGuardFnc(
    const uint64_t &epochIndex) noexcept {
  // acq_rel: acquire synchronizes with the registration fetch_add so that
  // shared state is visible; release ensures all operations performed under
  // this guard are visible to any thread that observes the count reaching
  // 0.
  if (1 == m_epochInFlightCount[epochIndex].fetch_sub(
               1, std::memory_order_acq_rel)) {
    auto ep{m_epochData.load(std::memory_order_acquire)};
    auto globalEpochIndex{calc_epoch_index(ep.m_id)};

    if (globalEpochIndex != epochIndex) {
      do {
        auto ptr{
            m_epochReclaimNode[epochIndex].load(std::memory_order_acquire)};
        if (nullptr != ptr) {
          if (!m_epochReclaimNode[epochIndex].compare_exchange_strong(
                  ptr, nullptr, std::memory_order_acq_rel,
                  std::memory_order_acquire)) {
            continue;
          }

          freeRetiredNodeList(ptr);
        }

        break;
      } while (true);
    }
  }
}

} // namespace dmn

#endif // DMN_BLOCKINGQUEUE_LF_HPP_
