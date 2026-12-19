/**
 * Copyright © 2025 - 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-pipe.hpp
 * @brief Dmn_Pipe: a FIFO pipe with non-blocking writers, optional background
 * processing, and opt-in deadline-scheduled writes.
 *
 * Overview
 * --------
 * Dmn_Pipe<T, QueueType> combines QueueType (ordinary FIFO storage),
 * Dmn_Io<T> (the read/write interface), and Dmn_Proc (an optional processing
 * thread). Producers enqueue without waiting for an item to be processed.
 *
 * Ordinary FIFO items are consumed in one of two ways:
 * - The caller blocks in read() or readAndProcess() until an item is available,
 *   or until a bulk-read timeout. read() is implemented through
 *   readAndProcess(), so these are one path. They do not start a thread. A
 *   dedicated reader is only a thread the caller starts and then uses for that
 *   same blocking call.
 * - If the constructor is given a processing task, the pipe itself starts one
 *   background worker with Dmn_Proc::exec. In ordinary mode that worker
 *   repeatedly calls readAndProcess(fn) for the next FIFO item. In
 *   scheduled-write mode the same worker runs scheduledProcessingLoop instead.
 *   It calls fn for a waiting FIFO item first, otherwise for the earliest
 *   scheduled item whose deadline has already passed. One wake processes every
 *   item with that same deadline, in submission order, before the worker waits
 *   for a later deadline. Scheduled delivery is not a third FIFO path.
 *
 * Scheduled writes are opt-in (enable_scheduled_writes). write() still enters
 * the FIFO. writeAt() copies or moves the item into m_scheduled_queue, a
 * std::multimap ordered by std::chrono::steady_clock deadline. Equal deadlines
 * keep submission order. Only the background worker drains that queue, and it
 * always prefers a ready FIFO item over a due scheduled item. read() and
 * readAndProcess() cannot see scheduled items. Scheduled mode requires a
 * non-empty task, because nothing else removes those items. It reuses the same
 * worker and does not add a thread. When nothing is ready, the worker waits
 * until an ordinary write arrives, a scheduled write becomes the new earliest
 * deadline, or that deadline is reached. A later or equal-deadline writeAt()
 * does not wake a wait already aimed at an earlier or equal deadline.
 *
 * Threading and cancellation
 * --------------------------
 * - In ordinary mode, push/pop synchronization is handled by QueueType. The
 *   pipe mutex protects processed-item accounting (m_count), the retained
 *   processing exception, and the check that rejects write() after that
 *   exception. The check holds the mutex across the push so a failure cannot
 *   be published between the check and the enqueue. The worker releases any
 *   queue lock before it later takes this mutex.
 * - In scheduled-write mode the same mutex also protects m_scheduled_queue,
 *   submitted-item accounting, worker wakeups, and the checks that reject
 *   write() and writeAt() after shutdown or a retained processing failure.
 *   The worker releases the mutex before invoking the callback.
 * - QueueType maintains its own shutdown state independently of this pipe's
 *   shutdown flag. Queue implementations with in-flight guards must base those
 *   guards on their own queue shutdown state. Setting the pipe flag does not
 *   by itself reject the worker's non-blocking FIFO polls.
 * - waitForEmpty() waits until processed accounting covers the items that were
 *   inbound at the call.
 * - A callback exception is retained and never cleared. It stops the
 *   background worker. After it is published, write() throws
 *   std::runtime_error and does not enqueue. writeAt() does the same when
 *   scheduled writes are enabled; otherwise it still throws std::logic_error.
 *   That rejection is not the callback exception. waitForEmpty() rethrows the
 *   original failure on every later call, including when a FIFO item remains.
 *   It does not wait for that leftover to be drained. The failure does not
 *   shut down QueueType. read() can still
 *   drain a leftover FIFO item, but it cannot see an item left in
 *   m_scheduled_queue. A bulk pop drops items not yet passed to the callback.
 *   The pipe is not reusable: destroy it and create another.
 *
 * Read / Write semantics
 * ----------------------
 * - write(const T&) copies item into the FIFO. write(T&&) moves it when the
 *   move constructor is noexcept (via QueueType::push). In scheduled-write
 *   mode either write also counts as accepted work and wakes the worker.
 *   After a processing callback has failed, write() throws std::runtime_error
 *   instead of enqueueing. That rejection is not the callback exception;
 *   waitForEmpty() still rethrows the original failure.
 * - writeAt(deadline, item) is valid only when scheduled writes are enabled.
 *   It enqueues into m_scheduled_queue and does not place the item where
 *   read() can pop it. It wakes the worker only when this item becomes the
 *   new head: the queue was empty, or this deadline is earlier than the
 *   previous head. A later or equal deadline does not wake an existing wait.
 *   After a processing callback has failed, writeAt() throws
 *   std::runtime_error and does not enqueue. That rejection is not the
 *   callback exception; waitForEmpty() still rethrows the original failure.
 * - read() blocks the calling thread until the next FIFO item is available and
 *   returns it in an engaged std::optional. Shutdown is not reported as
 *   std::nullopt. If shutdown closes the queue before an item is available,
 *   read() throws std::runtime_error. That is not a callback exception.
 * - readAndProcess(fn) blocks the calling thread the same way, then invokes fn
 *   with the item (moved where possible) before updating m_count. It does not
 *   start a background thread. If fn throws, the successful prefix is
 *   accounted, the rest of that pop is dropped, and the exception is retained.
 * - read(count, timeout) and readAndProcess(fn, count, timeout) apply only to
 *   the FIFO:
 *     1. If the FIFO already contains >= count items, return or process
 *        exactly count items immediately.
 *     2. If it contains fewer than count:
 *        - timeout == 0: block until count items are available. Zero means
 *          wait forever.
 *        - timeout > 0: wait up to timeout microseconds, measured from the
 *          first blocking wait inside the call. If the timeout expires, return
 *          or process whatever items are available, up to count, or none if
 *          the FIFO is still empty.
 *   The scheduled worker ignores these count and timeout arguments.
 * - If shutdown has already closed the FIFO, these reads throw
 *   std::runtime_error rather than returning an empty result.
 *
 * waitForEmpty() blocks until items that were inbound at the call have been
 * popped and processed. In scheduled-write mode it snapshots accepted ordinary
 * and scheduled writes. Either shutdown method can wake a waiter before that
 * snapshot has run. shutdownDiscardingScheduled() does so before joining, and
 * a discarded scheduled item is not a completed callback. A retained
 * processing exception is rethrown instead, without waiting for a leftover
 * FIFO item to be drained.
 *
 * Lifetime
 * --------
 * - An empty task is valid only when scheduled writes are disabled. Items then
 *   stay in the FIFO until the caller blocks in read() or readAndProcess(),
 *   on this thread or on a thread the caller starts.
 * - A non-empty task starts one background thread via Dmn_Proc::exec. If that
 *   thread cannot be started, construction throws.
 * - shutdown() joins that worker when one exists. In ordinary mode it shuts
 *   the FIFO down first so a blocked pop unblocks, and further pushes are
 *   rejected by the queue. In scheduled-write mode it stops accepting write()
 *   and writeAt() under the pipe mutex, keeps accepted scheduled items, and
 *   can wait until their deadlines before joining. Destruction calls
 *   shutdown(), not the discarding form.
 * - shutdownDiscardingScheduled() destroys scheduled items that have not
 *   started, wakes waitForEmpty() immediately, and still finishes a callback
 *   already running plus accepted immediate FIFO items.
 */

#ifndef DMN_PIPE_HPP_

#define DMN_PIPE_HPP_

#include "dmn-blockingqueue-mt.hpp"
#include "dmn-blockingqueue.hpp"
#include "dmn-debug.hpp"
#include "dmn-io.hpp"
#include "dmn-proc.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <vector>

// libstdc++ represents pthread cancellation with a forced-unwind exception.
#if defined(__GLIBCXX__)
#include <cxxabi.h>
#endif

namespace dmn {

/**
 * @brief FIFO I/O pipe with optional background processing and deadline writes.
 *
 * @tparam T Item type stored in the pipe.
 * @tparam QueueType Queue implementation used for ordinary writes.
 *
 * By default, the pipe retains its queue-backed read/write behavior. @c read()
 * and @c readAndProcess() block the calling thread and do not start one. A
 * dedicated reader is a thread the caller starts and then uses for those
 * calls. Supplying a processing task starts one background worker through
 * @c Dmn_Proc::exec, which repeatedly calls @c readAndProcess() for the next
 * FIFO item. Passing @c enable_scheduled_writes as @c true makes that same
 * worker run @c scheduledProcessingLoop instead. It calls @c fn for a waiting
 * FIFO item first, otherwise for the earliest scheduled item whose deadline
 * has already passed. One wake processes every item with that same deadline,
 * in submission order, before waiting for a later deadline. When no item is
 * ready, the worker sleeps until an ordinary write arrives, a scheduled write
 * becomes the new earliest deadline, or that deadline is reached. A later or
 * equal-deadline @c writeAt() does not wake a wait already aimed at the
 * current head. Calling @c writeAt() when scheduled writes are disabled throws
 * @c std::logic_error.
 * Scheduled items are delivered by the background worker; the synchronous
 * @c read() APIs access only ordinary FIFO writes. An empty processing task
 * is valid for ordinary writes: items accumulate in the FIFO until the caller
 * reads them. It is not valid with scheduled writes, because nothing else
 * drains @c m_scheduled_queue.
 *
 * In scheduled mode, @c waitForEmpty() snapshots accepted writes and waits for
 * that snapshot to finish. Both shutdown methods serialize their transition
 * against writes with the pipe mutex and reject later @c write() and
 * @c writeAt() calls. @c shutdown() then drains accepted work before joining
 * the worker when callbacks complete normally, so it can wait until pending
 * deadlines. @c shutdownDiscardingScheduled() instead destroys scheduled items
 * that have not started, notifies @c waitForEmpty() immediately, and joins
 * after any already-running callback and accepted immediate items finish.
 * Destruction calls @c shutdown(), not the discarding form. If a callback
 * throws, the worker stops and remaining accepted work is not drained. The
 * first failure is retained. In this mode @c waitForEmpty() wakes immediately
 * and rethrows it, even if FIFO or scheduled items remain. Later @c write()
 * and @c writeAt() throw @c std::runtime_error and do not enqueue. Callers
 * must serialize concurrent shutdown calls and ensure the pipe outlives its
 * callers and processing callback.
 *
 * A callback exception is never cleared. @c waitForEmpty() rethrows that
 * first failure on every later call. After it is published, @c write() throws
 * @c std::runtime_error and does not enqueue. @c writeAt() does the same when
 * scheduled writes are enabled; otherwise it still throws @c std::logic_error.
 * That rejection is not the callback exception. @c waitForEmpty() rethrows it
 * without waiting for a leftover FIFO item to be drained. The failure does not
 * shut down the underlying queue. @c read() can still drain a leftover FIFO
 * item, but it cannot see an item left in @c m_scheduled_queue. A bulk pop
 * drops items not yet passed to the callback. The pipe is not reusable.
 */
template <typename T, typename QueueType = Dmn_BlockingQueue_Mt<T>>
class Dmn_Pipe : public Dmn_Io<T>, private QueueType, private Dmn_Proc {
  static_assert(std::is_base_of_v<Dmn_BlockingQueue<QueueType, T>, QueueType>,
                "QueueType must inherit from dmn::Dmn_BlockingQueue<QueueType, "
                "T>");

  using Task = std::function<void(T &&)>;

public:
  using Dmn_Io<T>::write;

  /**
   * @brief Construct a Dmn_Pipe and optionally start a background processing
   * thread.
   *
   * @param name    Human-readable name forwarded to the underlying @c Dmn_Proc.
   * @param fn      Optional processing task invoked for each item dequeued by
   * the background thread. If empty, no background thread is started. Items
   * must then be consumed by blocking @c read() or @c readAndProcess() on the
   * calling thread, including a thread the caller starts for that purpose.
   * @param count   Number of items to dequeue per ordinary background-thread
   * iteration. Defaults to 1; ignored when scheduled writes are enabled.
   * @param timeout Timeout in microseconds passed to each pop call in the
   * ordinary background loop.  0 means wait indefinitely; ignored when
   * scheduled writes are enabled.
   * @param enable_scheduled_writes Opt into deadline-scheduled writes with
   * @c writeAt(). Defaults to @c false, preserving existing behavior. When
   * enabled, @p fn must be non-empty: scheduled items are stored separately
   * from the FIFO, and only the worker started by @p fn removes them.
   * @c read() cannot see them. With this flag false, an empty @p fn is valid
   * because @c write() accumulates in the FIFO for a later @c read().
   *
   * In scheduled mode, ordinary writes take priority over scheduled writes. The
   * worker waits until an ordinary write arrives, a scheduled write becomes the
   * new earliest deadline, or that deadline is reached. A later or
   * equal-deadline writeAt() does not wake a wait already aimed at the current
   * head.
   *
   * @throws std::invalid_argument if scheduled writes are enabled without a
   * processing task. That combination would accept unreachable work and leave
   * shutdown with no worker to drain it.
   * @throws std::runtime_error if a requested background worker cannot be
   * started.
   */
  explicit Dmn_Pipe(std::string_view name, Dmn_Pipe::Task fn = {},
                    size_t count = 1, long timeout = 0,
                    bool enable_scheduled_writes = false);

  /**
   * @brief Destroy the pipe, stopping any background processing thread and
   * releasing resources.
   */
  virtual ~Dmn_Pipe() noexcept;

  Dmn_Pipe(const Dmn_Pipe<T, QueueType> &obj) = delete;
  Dmn_Pipe<T, QueueType> &operator=(const Dmn_Pipe<T, QueueType> &obj) = delete;
  Dmn_Pipe(Dmn_Pipe<T, QueueType> &&obj) = delete;
  Dmn_Pipe<T, QueueType> &operator=(Dmn_Pipe<T, QueueType> &&obj) = delete;

  /**
   * @brief Read and return the item from the pipe.
   *
   * Blocks the calling thread until the next ordinary FIFO item is available.
   * This does not start a thread and cannot see @c m_scheduled_queue. If
   * shutdown closes the queue before an item is available, this throws. It
   * does not return @c std::nullopt for shutdown, and the exception is not a
   * retained callback exception.
   *
   * @return The next item, wrapped in an engaged optional.
   * @throws std::runtime_error if shutdown closes the empty queue while waiting
   * or before this call starts.
   */
  auto read() -> std::optional<T> override;

  /**
   * @brief Read and return the next item from the pipe.
   *
   * Blocks the calling thread. This reads only the ordinary FIFO and cannot see
   * @c m_scheduled_queue. It does not start a thread.
   *
   * Detailed semantics:
   * - count > 0 is required (asserted).
   * - If the pipe has >= count items, this returns exactly count items.
   * - If the pipe is empty or less than count:
   *   - timeout == 0: wait indefinitely for count items (return exactly count).
   *   - timeout > 0: wait up to timeout microseconds for items.
   *     * If timeout expires and there is at least one item, return 1..count
   *       items (the current pipe data size).
   *     * If timeout expires and the pipe is still empty, the function returns
   *       an empty vector.
   *
   * The returned vector contains moved items removed from the pipe.
   *
   * @param count   Number of desired items (must be > 0).
   * @param timeout Timeout in microseconds for waiting for the full count.
   *
   * @return Vector of items (size == count on success without timeout, or
   * between 1 and count if a timeout occurred after at least one item
   * was produced).
   * @throws std::runtime_error if the underlying queue has been shut down.
   */
  auto read(size_t count, long timeout = 0) -> std::vector<T> override;

  /**
   * @brief Read the next item from the pipe and invoke the provided task.
   *
   * Blocks the calling thread until FIFO items are available or the read
   * timeout expires. This does not start a thread and cannot see @c
   * m_scheduled_queue. The task is invoked before the internal bookkeeping
   * mutex is acquired to update the processed-item count (`m_count`) and signal
   * waiting threads. Items are passed to `fn` using move semantics when
   * possible. If a callback throws, the successful prefix is accounted and the
   * failed item is not. Any later items from that same pop are dropped, not
   * requeued. The first exception is retained and rethrown to the caller.
   * Later @c write() throws @c std::runtime_error and does not enqueue. That
   * rejection is not this exception. @c waitForEmpty() rethrows the retained
   * failure. The pipe is not reusable.
   *
   * @param fn The functor to process the next item popped from the pipe
   *
   * @return The number of items read and processed.
   * @throws The callback exception, if processing fails.
   */
  auto readAndProcess(Dmn_Pipe::Task fn, size_t count = 1,
                      long timeout = 0) -> size_t;

  /**
   * @brief Write (copy) an item into the pipe.
   *
   * This call enqueues a copy of `item` into the FIFO. Writing is non-blocking;
   * any blocking behavior is determined by the underlying Dmn_BlockingQueue
   * implementation. In scheduled-write mode it wakes the background worker
   * and counts as accepted work for @c waitForEmpty().
   *
   * @param item The data item to be copied into the pipe
   * @throws std::runtime_error if a processing callback has already failed.
   * That rejection is not the callback exception; @c waitForEmpty() still
   * rethrows the original failure. In scheduled-write mode, shutdown also
   * throws @c std::runtime_error. In ordinary mode, shutdown is rejected by
   * QueueType, which throws its own @c std::runtime_error.
   */
  void write(const T &item) override;

  /**
   * @brief Write (move) an item into the pipe.
   *
   * This call attempts to move `item` into the FIFO. If move construction is
   * noexcept it will move; otherwise behavior follows Dmn_BlockingQueue push
   * policy. In scheduled-write mode it wakes the background worker and counts
   * as accepted work for @c waitForEmpty().
   *
   * @param item The data item to be moved into the pipe
   * @throws std::runtime_error if a processing callback has already failed.
   * That rejection is not the callback exception; @c waitForEmpty() still
   * rethrows the original failure. In scheduled-write mode, shutdown also
   * throws @c std::runtime_error. In ordinary mode, shutdown is rejected by
   * QueueType, which throws its own @c std::runtime_error.
   */
  void write(T &&item) override;

  /**
   * @brief Schedule an item to be processed no earlier than @p deadline.
   *
   * This is only available on pipes constructed with
   * @c enable_scheduled_writes set to @c true. The scheduled item is ordered by
   * deadline; ordinary @c write() items retain priority and FIFO ordering.
   * Equal deadlines are processed in submission order. The worker is notified
   * only when this item becomes the new head: the queue was empty, or this
   * deadline is earlier than the previous head. A later or equal deadline does
   * not wake an existing wait.
   *
   * @param deadline Earliest processing time according to
   * @c std::chrono::steady_clock.
   * @param item Item to copy into the scheduled queue.
   * @throws std::logic_error if scheduled writes were not enabled.
   * @throws std::runtime_error if the pipe is shutting down or a processing
   * callback has already failed. The failure rejection is not the callback
   * exception; @c waitForEmpty() still rethrows the original failure.
   * @throws std::exception or another exception propagated by T's copy
   * constructor or by the scheduled queue's allocator.
   */
  void writeAt(std::chrono::steady_clock::time_point deadline, const T &item);

  /**
   * @brief Schedule a moved item to be processed no earlier than @p deadline.
   *
   * This is only available on pipes constructed with
   * @c enable_scheduled_writes set to @c true. Ordinary @c write() items retain
   * priority and FIFO ordering; equal scheduled deadlines retain submission
   * order. The worker is notified only when this item becomes the new head.
   * A later or equal deadline does not wake an existing wait.
   *
   * @param deadline Earliest processing time according to
   * @c std::chrono::steady_clock.
   * @param item Item to move into the scheduled queue.
   * @throws std::logic_error if scheduled writes were not enabled.
   * @throws std::runtime_error if the pipe is shutting down or a processing
   * callback has already failed. The failure rejection is not the callback
   * exception; @c waitForEmpty() still rethrows the original failure.
   * @throws std::exception or another exception propagated by T's move or copy
   * constructor or by the scheduled queue's allocator.
   */
  void writeAt(std::chrono::steady_clock::time_point deadline, T &&item);

  /**
   * @brief Block until the pipe is empty and all inbound items are processed.
   *
   * The function waits until all items that were reported inbound at the
   * time of the call have been popped and processed (i.e., `m_count` has
   * advanced to cover them). In scheduled-write mode it snapshots accepted
   * ordinary and scheduled writes and waits for that snapshot. Either shutdown
   * method may cause a waiting call to return before the snapshot has
   * completed. @c shutdownDiscardingScheduled() wakes this wait when it is
   * called, before the worker joins; the returned count does not mean a
   * discarded scheduled item ran. A processing exception is retained. In
   * scheduled mode this wait wakes and rethrows it, even if FIFO or scheduled
   * items remain. Ordinary mode does the same: a leftover FIFO item does not
   * keep this wait blocked. Later calls rethrow the same exception. A blocked
   * @c read() is not told about the failure; @c shutdown() closes the queue
   * and wakes that read with @c std::runtime_error. The rejection thrown by a
   * later @c write() is not the callback exception.
   *
   * Producers must be externally coordinated when callers require the
   * snapshot to include every write in a larger logical operation.
   *
   * @return The number of items in the completed snapshot.
   * @throws The first exception raised during processing or by the worker.
   */
  auto waitForEmpty() -> uint64_t override;

  /**
   * @brief Shut down now, discarding scheduled items that have not started.
   *
   * Sets the same shutdown flag as @c shutdown(), so later @c write() and
   * @c writeAt() calls fail. Items still in the scheduled queue are destroyed
   * without invoking the processing task. @c waitForEmpty() is notified before
   * the worker is joined, so a waiter does not block until a future deadline.
   * A callback already running, and immediate FIFO items already accepted,
   * still run to completion. In ordinary mode there is no scheduled queue to
   * discard; the call still rejects later writes, wakes @c waitForEmpty(), and
   * joins any worker.
   *
   * This does not change destruction. The destructor calls @c shutdown(), which
   * keeps waiting for accepted scheduled deadlines. A later call to either
   * shutdown method is a no-op. Callers must serialize concurrent shutdown
   * calls, since the underlying @c Dmn_Proc lifecycle is not synchronized.
   *
   * @throws std::runtime_error if joining the background worker fails.
   *
   * @see shutdown()
   */
  void shutdownDiscardingScheduled();

protected:
  /**
   * @brief Return @c true if the shutdown flag has been set on this pipe.
   *
   * @return @c true when @c shutdown() or @c shutdownDiscardingScheduled() has
   * been called, @c false otherwise.
   */
  virtual auto isShutdown() -> bool override {
    return m_shutdown_flag.test(std::memory_order_acquire);
  }

  /**
   * @brief Initiate an orderly shutdown of the pipe.
   *
   * In scheduled mode, sets the atomic shutdown flag while holding @c m_mutex,
   * then notifies and joins the worker before shutting down the underlying
   * queue so accepted work can drain if callbacks complete normally. Scheduled
   * items are not discarded; the join can therefore wait until pending
   * deadlines. Ordinary mode sets the flag and shuts down the underlying queue
   * first to unblock the worker. If a callback has already failed, the worker
   * has stopped and remaining accepted work is not drained. Ordinary shutdown
   * still closes the queue, which unblocks a @c read() blocked on an empty
   * FIFO. That read then throws; it does not observe the callback exception.
   * Subsequent calls are no-ops, including a call after
   * @c shutdownDiscardingScheduled(). Callers must serialize concurrent calls
   * to shutdown(), since the underlying @c Dmn_Proc lifecycle is not
   * synchronized.
   *
   * @throws std::runtime_error if joining the background worker fails.
   *
   * @see shutdownDiscardingScheduled()
   */
  virtual void shutdown() override {
    if (isShutdown()) {
      return;
    }

    if (m_scheduled_writes_enabled) {
      {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (isShutdown()) {
          return;
        }

        m_shutdown_flag.test_and_set(std::memory_order_release);
      }

      m_work_cond.notify_all();
      m_empty_cond.notify_all();
      Dmn_Proc::wait();
      QueueType::shutdown();

      return;
    }

    m_shutdown_flag.test_and_set(std::memory_order_release);

    QueueType::shutdown();

    if (m_hasFn) {
      Dmn_Proc::wait();
    }
  }

private:
  using ScheduledQueue =
      std::multimap<std::chrono::steady_clock::time_point, T>;

  using QueueType::pop;
  using QueueType::popNoWait;
  using QueueType::push;

  /**
   * @brief Reject an empty read closed by shutdown.
   *
   * An already-admitted bulk pop returns an empty result when shutdown wakes
   * it. @c read() must not report that as @c std::nullopt. A read started
   * after shutdown is already rejected by the queue. Either case is a queue
   * @c std::runtime_error, not a retained callback exception.
   */
  void rejectEmptyReadClosedByShutdown() {
    if (isShutdown() || QueueType::isShutdown()) {
      throw std::runtime_error("pop is interrupted, and return without data");
    }
  }

  /**
   * @brief Run the scheduled worker until shutdown and accepted work drain.
   *
   * The caller holds no pipe lock on entry. The loop selects ordinary queue
   * items before due scheduled items and releases @c m_mutex while invoking
   * @p fn. When a deadline is due, every item with that same deadline is
   * processed, in submission order, before the loop waits for a later deadline.
   * A waiting FIFO item is still taken before the next scheduled item. The loop
   * waits on @c m_work_cond when no item is ready. An ordinary write or a new
   * earliest deadline interrupts that wait. A later or equal-deadline
   * @c writeAt() does not. A callback exception propagates to the worker
   * boundary, is retained, and stops the loop. Later writes are rejected.
   *
   * @param fn Callback invoked for each selected item.
   */
  void scheduledProcessingLoop(const Dmn_Pipe::Task &fn);

  void retainProcessingFailure(std::exception_ptr failure) {
    if (!m_processing_exception) {
      m_processing_exception = std::move(failure);
    }
    m_processing_failed.test_and_set(std::memory_order_release);
  }

  void wakeProcessingFailureWaiters() {
    m_empty_cond.notify_all();
    m_work_cond.notify_all();
    // The queue wait must observe the failure without being shut down, so a
    // leftover FIFO item remains readable.
    QueueType::notifyWaitForEmpty();
  }

  void recordProcessingFailure(std::exception_ptr failure) {
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      retainProcessingFailure(std::move(failure));
    }

    wakeProcessingFailureWaiters();
  }

  auto hasProcessingFailure() -> bool {
    std::lock_guard<std::mutex> lock(m_mutex);

    return static_cast<bool>(m_processing_exception);
  }

  /**
   * @brief Reject admission after a processing callback has failed.
   *
   * The caller must hold @c m_mutex. This is a pipe-level terminal state. It
   * does not shut down QueueType, and it does not replace the callback
   * exception rethrown by @c waitForEmpty().
   */
  void rejectIfFailed(const char *what) {
    if (m_processing_exception) {
      throw std::runtime_error(what);
    }
  }

  auto abandonWaitForEmpty() -> bool override {
    return m_processing_failed.test(std::memory_order_acquire);
  }

  void rethrowProcessingFailure() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_processing_exception) {
      std::rethrow_exception(m_processing_exception);
    }
  }

  std::mutex m_mutex{}; ///< Protects accounting, the retained exception, and
                        ///< write admission.
  std::condition_variable
      m_empty_cond{}; ///< Signalled when accounting catches up or a processing
                      ///< failure is retained.
  std::condition_variable m_work_cond{}; ///< Wakes for a FIFO write, a new
                                         ///< earliest deadline, shutdown, or a
                                         ///< retained processing failure.
  ScheduledQueue m_scheduled_queue{};    ///< Work ordered by deadline.
  size_t m_count{}; ///< Total number of items processed (popped and handled).
  uint64_t m_submitted_count{}; ///< Accepted writes in scheduled mode.
  std::exception_ptr
      m_processing_exception{};           ///< First processing/worker failure.
  std::atomic_flag m_processing_failed{}; ///< Set when that failure is stored.
  std::atomic_flag m_shutdown_flag{};     ///< Set by either shutdown method.
  bool m_hasFn{}; ///< @c true when a background processing task was provided.
  bool m_scheduled_writes_enabled{}; ///< Selects the deadline-aware worker.
}; // class Dmn_Pipe

template <typename T, typename QueueType>
Dmn_Pipe<T, QueueType>::Dmn_Pipe(std::string_view name, Dmn_Pipe::Task fn,
                                 size_t count, long timeout,
                                 bool enable_scheduled_writes)
    : Dmn_Proc{name}, m_hasFn{nullptr != fn},
      m_scheduled_writes_enabled{enable_scheduled_writes} {
  // m_scheduled_queue is drained only by scheduledProcessingLoop. Without
  // fn that loop never starts, and read() pops only the ordinary FIFO, so a
  // writeAt() item would be accepted and then unreachable. Shutdown also joins
  // that worker to drain pending deadlines. An empty fn is fine when scheduled
  // writes are disabled: write() stays on the FIFO until the caller reads it.
  if (m_scheduled_writes_enabled && !fn) {
    throw std::invalid_argument(
        "Dmn_Pipe scheduled writes require a processing task");
  }

  if (fn) {
    bool execSuccess{};

    if (m_scheduled_writes_enabled) {
      execSuccess = exec([this, fn = std::move(fn)]() {
        try {
          scheduledProcessingLoop(fn);
        }
#if defined(__GLIBCXX__)
        catch (const __cxxabiv1::__forced_unwind &) {
          throw;
        }
#endif
        catch (...) {
          recordProcessingFailure(std::current_exception());
        }
      });
    } else {
      execSuccess = exec([this, fn = std::move(fn), count, timeout]() {
        while (true) {
          Dmn_Proc::yield();

          try {
            readAndProcess(fn, count, timeout);
          }
#if defined(__GLIBCXX__)
          catch (const __cxxabiv1::__forced_unwind &) {
            throw;
          }
#endif
          catch (...) {
            recordProcessingFailure(std::current_exception());

            break;
          }

          // This check runs inside the worker after startup and determines
          // when its processing loop should exit.
          if (isShutdown() || hasProcessingFailure()) {
            break;
          }
        }
      });
    }

    if (!execSuccess) {
      // Startup failure leaves no worker to process queued work, so fail
      // construction instead of returning an unusable pipe.
      throw std::runtime_error("failed to start Dmn_Pipe worker");
    }
  }
}

template <typename T, typename QueueType>
Dmn_Pipe<T, QueueType>::~Dmn_Pipe() noexcept try {
  shutdown();
} catch (...) {
  // explicit return to resolve exception as destructor must be noexcept
  return;
}

template <typename T, typename QueueType>
void Dmn_Pipe<T, QueueType>::shutdownDiscardingScheduled() {
  if (isShutdown()) {
    return;
  }

  // Move scheduled items out under the mutex, then destroy them after
  // releasing it so their destructors cannot deadlock on this pipe.
  ScheduledQueue discarded{};
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (isShutdown()) {
      return;
    }

    discarded.swap(m_scheduled_queue);
    m_shutdown_flag.test_and_set(std::memory_order_release);
  }

  discarded.clear();

  // Wake waitForEmpty() before joining. The worker may still be finishing an
  // admitted callback or an immediate item.
  m_work_cond.notify_all();
  m_empty_cond.notify_all();

  if (m_scheduled_writes_enabled) {
    Dmn_Proc::wait();
    QueueType::shutdown();

    return;
  }

  QueueType::shutdown();

  if (m_hasFn) {
    Dmn_Proc::wait();
  }
}

template <typename T, typename QueueType>
auto Dmn_Pipe<T, QueueType>::read() -> std::optional<T> {
  std::optional<T> data{};

  readAndProcess([&data](T &&item) { data = std::move_if_noexcept(item); });

  if (!data) {
    rejectEmptyReadClosedByShutdown();
  }

  return data;
}

template <typename T, typename QueueType>
auto Dmn_Pipe<T, QueueType>::read(size_t count,
                                  long timeout) -> std::vector<T> {
  std::vector<T> dataList{};

  readAndProcess([&dataList](T &&item) { dataList.push_back(std::move(item)); },
                 count, timeout);

  if (dataList.empty()) {
    rejectEmptyReadClosedByShutdown();
  }

  return std::move(dataList);
}

template <typename T, typename QueueType>
auto Dmn_Pipe<T, QueueType>::readAndProcess(Dmn_Pipe::Task fn, size_t count,
                                            long timeout) -> size_t {
  auto dataList{this->pop(count, timeout)};

  size_t processedCount{};

  try {
    if (fn) {
      for (auto &item : dataList) {
        Dmn_Proc::testcancel();

        fn(std::move_if_noexcept(item));
        ++processedCount;
      }
    } else {
      processedCount = dataList.size();
    }
  }
#if defined(__GLIBCXX__)
  catch (const __cxxabiv1::__forced_unwind &) {
    throw;
  }
#endif
  catch (...) {
    const auto failure{std::current_exception()};

    {
      std::lock_guard<std::mutex> lock(m_mutex);
      m_count += processedCount;
      retainProcessingFailure(failure);
    }

    wakeProcessingFailureWaiters();

    throw;
  }

  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_count += processedCount;
  }

  m_empty_cond.notify_all();

  return processedCount;
}

template <typename T, typename QueueType>
void Dmn_Pipe<T, QueueType>::write(const T &item) {
  if (m_scheduled_writes_enabled) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (isShutdown()) {
      throw std::runtime_error("Dmn_Pipe: write attempted on shutdown pipe");
    }

    rejectIfFailed("Dmn_Pipe: write attempted on failed pipe");
    QueueType::push(item);
    ++m_submitted_count;
    m_work_cond.notify_one();

    return;
  }

  // Hold the mutex across the check and push. Releasing it first would let a
  // callback failure be published and still admit this item.
  std::lock_guard<std::mutex> lock(m_mutex);
  rejectIfFailed("Dmn_Pipe: write attempted on failed pipe");
  QueueType::push(item);
}

template <typename T, typename QueueType>
void Dmn_Pipe<T, QueueType>::write(T &&item) {
  if (m_scheduled_writes_enabled) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (isShutdown()) {
      throw std::runtime_error("Dmn_Pipe: write attempted on shutdown pipe");
    }

    rejectIfFailed("Dmn_Pipe: write attempted on failed pipe");
    QueueType::push(std::move_if_noexcept(item));
    ++m_submitted_count;
    m_work_cond.notify_one();

    return;
  }

  // Hold the mutex across the check and push. Releasing it first would let a
  // callback failure be published and still admit this item.
  std::lock_guard<std::mutex> lock(m_mutex);
  rejectIfFailed("Dmn_Pipe: write attempted on failed pipe");
  QueueType::push(std::move_if_noexcept(item));
}

template <typename T, typename QueueType>
void Dmn_Pipe<T, QueueType>::writeAt(
    std::chrono::steady_clock::time_point deadline, const T &item) {
  if (!m_scheduled_writes_enabled) {
    throw std::logic_error(
        "Dmn_Pipe: writeAt requires scheduled writes to be enabled");
  }

  std::lock_guard<std::mutex> lock(m_mutex);
  if (isShutdown()) {
    throw std::runtime_error("Dmn_Pipe: writeAt attempted on shutdown pipe");
  }

  rejectIfFailed("Dmn_Pipe: writeAt attempted on failed pipe");

  // Wake only when this item becomes the earliest deadline. A later insert
  // leaves the worker's existing wait_until aimed at the current head.
  const auto inserted{m_scheduled_queue.emplace(deadline, item)};
  ++m_submitted_count;
  if (inserted == m_scheduled_queue.begin()) {
    m_work_cond.notify_one();
  }
}

template <typename T, typename QueueType>
void Dmn_Pipe<T, QueueType>::writeAt(
    std::chrono::steady_clock::time_point deadline, T &&item) {
  if (!m_scheduled_writes_enabled) {
    throw std::logic_error(
        "Dmn_Pipe: writeAt requires scheduled writes to be enabled");
  }

  std::lock_guard<std::mutex> lock(m_mutex);
  if (isShutdown()) {
    throw std::runtime_error("Dmn_Pipe: writeAt attempted on shutdown pipe");
  }

  rejectIfFailed("Dmn_Pipe: writeAt attempted on failed pipe");

  // Wake only when this item becomes the earliest deadline. A later insert
  // leaves the worker's existing wait_until aimed at the current head.
  const auto inserted{
      m_scheduled_queue.emplace(deadline, std::move_if_noexcept(item))};
  ++m_submitted_count;
  if (inserted == m_scheduled_queue.begin()) {
    m_work_cond.notify_one();
  }
}

template <typename T, typename QueueType>
auto Dmn_Pipe<T, QueueType>::waitForEmpty() -> uint64_t {
  if (m_scheduled_writes_enabled) {
    std::unique_lock<std::mutex> lock(m_mutex);

    Dmn_Proc::testcancel();
    const auto inbound_count{m_submitted_count};

    m_empty_cond.wait(lock, [this, inbound_count] {
      return m_count >= inbound_count || m_processing_exception || isShutdown();
    });

    if (m_processing_exception) {
      std::rethrow_exception(m_processing_exception);
    }

    return inbound_count;
  }

  if (m_processing_failed.test(std::memory_order_acquire)) {
    rethrowProcessingFailure();
  }

  uint64_t inbound_count{};

  inbound_count = QueueType::waitForEmpty();

  if (m_processing_failed.test(std::memory_order_acquire)) {
    rethrowProcessingFailure();
  }

  std::unique_lock<std::mutex> lock(m_mutex);

  Dmn_Proc::testcancel();

  m_empty_cond.wait(lock, [this, inbound_count] {
    return m_count >= inbound_count || m_processing_exception || isShutdown();
  });

  if (m_processing_exception) {
    std::rethrow_exception(m_processing_exception);
  }

  return inbound_count;
}

template <typename T, typename QueueType>
void Dmn_Pipe<T, QueueType>::scheduledProcessingLoop(const Dmn_Pipe::Task &fn) {
  auto deliver = [this, &fn](T &&item) {
    fn(std::move_if_noexcept(item));

    {
      std::lock_guard<std::mutex> lock(m_mutex);
      ++m_count;
    }

    m_empty_cond.notify_all();
  };

  while (true) {
    std::optional<T> immediate{};
    std::optional<std::chrono::steady_clock::time_point> due_deadline{};

    {
      std::unique_lock<std::mutex> lock(m_mutex);

      while (true) {
        if (m_processing_exception) {
          return;
        }

        if (auto immediate_item{QueueType::popNoWait()}) {
          immediate.emplace(std::move_if_noexcept(*immediate_item));

          break;
        }

        if (m_scheduled_queue.empty()) {
          if (isShutdown()) {
            return;
          }

          m_work_cond.wait(lock);

          continue;
        }

        const auto deadline{m_scheduled_queue.begin()->first};
        if (deadline > std::chrono::steady_clock::now()) {
          m_work_cond.wait_until(lock, deadline);

          continue;
        }

        // This deadline is due. Drain every item that shares it before waiting
        // for a later one. Take them one at a time below so a throwing
        // callback leaves the rest queued.
        due_deadline = deadline;

        break;
      }
    }

    if (immediate) {
      deliver(std::move(*immediate));

      continue;
    }

    while (due_deadline) {
      std::optional<T> item{};

      {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_processing_exception) {
          return;
        }

        // A FIFO item still wins before the next same-deadline item. It does
        // not end this deadline group, so the worker does not wait yet.
        if (auto immediate_item{QueueType::popNoWait()}) {
          item.emplace(std::move_if_noexcept(*immediate_item));
        } else if (!m_scheduled_queue.empty() &&
                   m_scheduled_queue.begin()->first == *due_deadline) {
          item.emplace(std::move(m_scheduled_queue.begin()->second));
          m_scheduled_queue.erase(m_scheduled_queue.begin());
        } else {
          break;
        }
      }

      deliver(std::move(*item));
    }
  }
}

} // namespace dmn

#endif // DMN_PIPE_HPP_
