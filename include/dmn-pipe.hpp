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
 * Dmn_Io<T> (the read/write interface), and Dmn_Proc (at most one processing
 * thread). Producers enqueue without waiting for an item to be processed.
 *
 * Ordinary FIFO items are consumed in one of two ways. These are alternatives,
 * not two equivalent background paths:
 * - read() and readAndProcess() block the calling thread until an item is
 *   available, or until a bulk-read timeout. They do not start a thread. A
 *   dedicated reader is a thread the caller starts and then uses for those
 *   blocking calls.
 * - A processing task starts one background worker with Dmn_Proc::exec, whether
 *   or not scheduled writes are enabled. Scheduled mode uses that same worker.
 *   It does not start a second thread. In ordinary mode the worker repeatedly
 *   calls readAndProcess(fn) for the next FIFO item. In scheduled mode it does
 *   not call readAndProcess(). On each wake it appends every already-due
 *   scheduled item to the FIFO tail, then takes one FIFO item for fn.
 *
 * Scheduled writes are opt-in (enable_scheduled_writes). That mode always
 * starts the same one worker, even when no processing task is supplied. It
 * does not start a second thread. write() still enters the FIFO. writeAt()
 * copies or moves the item into m_scheduled_queue, a std::multimap ordered by
 * std::chrono::steady_clock deadline. Equal deadlines keep submission order.
 * The worker wakes at the earliest deadline, or when a FIFO write or a new
 * head deadline arrives. A later or equal-deadline writeAt() does not wake a
 * wait already aimed at an earlier or equal deadline.
 *
 * On each wake the worker appends every already-due scheduled item to the FIFO
 * tail, in deadline and submission order, while holding the pipe mutex. A
 * concurrent write() cannot split that set or jump ahead of it. Items already
 * in the FIFO stay ahead. Items written while fn is running also stay ahead
 * until the next wake, because the append happens then, not during the
 * callback. After the append, a later write() queues behind those due items.
 * With a live task the worker then takes one FIFO item for fn. read() can take
 * an appended item too; both share the FIFO. Without a task, or after that
 * task has failed, the worker does not pop the FIFO. The append is not
 * processing. read() or readAndProcess() consumes the item. A not-yet-due item
 * stays in the scheduled queue.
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
 * - A callback exception is retained and never cleared. After it is published,
 *   the same worker stops calling fn. write() throws std::runtime_error and
 *   does not enqueue. writeAt() does the same when scheduled writes are
 *   enabled; otherwise it still throws std::logic_error. That rejection is
 *   not the callback exception. waitForEmpty() rethrows the original failure
 *   on every later call, including when a FIFO item remains. It does not wait
 *   for that leftover to be drained. The failure does not shut down
 *   QueueType. read() can still drain a leftover FIFO item. In scheduled mode
 *   the worker keeps appending already-due accepted items to the FIFO and
 *   does not call fn, so read() can drain those too. A not-yet-due item stays
 *   in m_scheduled_queue until its deadline or until shutdown drops it. A bulk
 *   pop drops items not yet passed to the callback. The pipe is not reusable:
 *   destroy it and create another.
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
 *   It enqueues into m_scheduled_queue. read() cannot pop it until the worker
 *   appends it, and the worker appends it only when no processing task is
 *   calling fn. With a live task, the worker passes a due item to fn directly.
 *   writeAt() wakes the worker only when this item becomes the new head: the
 *   queue was empty, or this deadline is earlier than the previous head. A
 *   later or equal deadline does not wake an existing wait.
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
 *   An empty readAndProcess() callback throws std::logic_error before the pop,
 *   so it does not destroy the batch. An empty constructor task is different:
 *   that is valid and means no background worker in ordinary mode.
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
 *   The scheduled worker ignores these count and timeout arguments. It takes
 *   one FIFO item, or one due scheduled item, at a time and waits indefinitely.
 * - If shutdown has already closed the FIFO, these reads throw
 *   std::runtime_error rather than returning an empty result.
 *
 * waitForEmpty() blocks until items that were inbound at the call have been
 * popped and processed. In scheduled-write mode it snapshots accepted ordinary
 * and scheduled writes. Either shutdown method can wake a waiter before that
 * snapshot has run. Ordinary shutdown() notifies the accounting wait after
 * setting its flag and before joining, so a waiter already blocked there
 * observes the flag. The returned count is that inbound count, not proof that
 * every item was processed. shutdownDiscardingScheduled() wakes the waiter
 * before joining, and a discarded scheduled item is not a completed callback.
 * A retained
 * processing exception is rethrown instead, without waiting for a leftover
 * FIFO item to be drained.
 *
 * Lifetime
 * --------
 * - An empty task is valid. Without scheduled writes, no worker starts and
 *   items stay in the FIFO until the caller blocks in read() or
 *   readAndProcess(), on this thread or on a thread the caller starts. With
 *   scheduled writes, the one worker still starts and appends due items to
 *   that FIFO for the same callers.
 * - A non-empty task starts one background thread via Dmn_Proc::exec. Scheduled
 *   mode starts that same thread even when the task is empty. If it cannot be
 *   started, construction throws. There is no second worker.
 * - shutdown() joins that worker when it exists. In ordinary mode it shuts the
 *   FIFO down first so a blocked pop unblocks, and further pushes are rejected
 *   by the queue. An external reader blocked in read() is not that worker.
 *   shutdown() returns after the admitted pop leaves; read() then throws.
 *   Join the external reader. pthread_cancel during that exception is SIGTRAP
 *   on Darwin. In scheduled-write mode with a live processing task it stops
 *   accepting write() and writeAt(), delivers accepted FIFO items and then due
 *   scheduled items to fn, and waits through pending deadlines before joining.
 *   Without a processing task, or after a callback failure, shutdown() does
 *   not wait for an external FIFO reader before closing the FIFO, and it does
 *   not wait for a future deadline. It stops the worker, destroys items not
 *   yet appended, and closes the FIFO. The caller still joins that external
 *   reader after shutdown returns. Destruction calls shutdown(), not the
 *   discarding form.
 * - shutdownDiscardingScheduled() destroys scheduled items that have not been
 *   taken or appended, wakes waitForEmpty() immediately, and still finishes a
 *   callback already running plus accepted FIFO items, including items already
 *   appended.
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
#include <string>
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
 * @c Dmn_Proc::exec. In ordinary mode that worker repeatedly calls
 * @c readAndProcess() for the next FIFO item. Passing
 * @c enable_scheduled_writes as @c true starts that same one worker even when
 * the task is empty. It does not start a second thread. On each wake the
 * worker appends every already-due scheduled item to the FIFO tail, then, if
 * the task is live, takes one FIFO item for @c fn. @c read() can take an
 * appended item. Without a task, or after the task has failed, the worker
 * does not pop the FIFO. A later or equal-deadline
 * @c writeAt() does not wake a wait already aimed at the current head. Calling
 * @c writeAt() when scheduled writes are disabled throws @c std::logic_error.
 * An empty processing task is valid in both modes. Without a task, due items
 * accumulate in the FIFO until the caller reads them.
 *
 * In scheduled mode, @c waitForEmpty() snapshots accepted writes and waits
 * until they have been consumed, so it also waits through a deadline.
 * Appending an item to the FIFO is not consumption. Its return value is the
 * inbound count, including when shutdown wakes the wait early. Scheduled
 * shutdown and @c shutdownDiscardingScheduled() take the pipe mutex around
 * the transition that rejects later @c write() and @c writeAt() calls.
 * Ordinary @c shutdown() sets the flag and notifies the accounting wait
 * without that mutex, then closes the FIFO. @c shutdown() with a live
 * processing task appends due items as their deadlines arrive and delivers the
 * FIFO to @c fn before joining, so it can wait until pending deadlines. Without
 * a processing task, or after a callback failure, it does not wait for a future
 * deadline or an external reader. @c shutdownDiscardingScheduled() destroys
 * items not yet taken or appended, notifies @c waitForEmpty() immediately, and
 * joins after any already-running callback and accepted FIFO items finish.
 * Destruction calls @c shutdown(), not the discarding form. If a callback
 * throws, the worker stops calling @c fn and appends already-due items so @c
 * read() can drain them. The first failure is retained. @c waitForEmpty() wakes
 * immediately and rethrows it, even if FIFO or scheduled items remain. Later
 * @c write() and @c writeAt() throw @c std::runtime_error and do not enqueue.
 * Callers must serialize concurrent shutdown calls and ensure the pipe
 * outlives its callers and processing callback.
 *
 * A callback exception is never cleared. @c waitForEmpty() rethrows that
 * first failure on every later call. After it is published, @c write() throws
 * @c std::runtime_error and does not enqueue. @c writeAt() does the same when
 * scheduled writes are enabled; otherwise it still throws @c std::logic_error.
 * That rejection is not the callback exception. @c waitForEmpty() rethrows it
 * without waiting for a leftover FIFO item to be drained. The failure does not
 * shut down the underlying queue. @c read() can still drain a leftover FIFO
 * item. The worker still appends an already-due scheduled item after the
 * failure, so @c read() can drain that too. A not-yet-due item stays invisible
 * until its deadline. A bulk pop drops items not yet passed to the callback.
 * The pipe is not reusable.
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
   * @param fn      Optional processing task invoked for each FIFO item dequeued
   * by the background thread. If empty, and scheduled writes are disabled, no
   * thread is started. Items must then be consumed by blocking @c read() or
   * @c readAndProcess() on the calling thread, including a thread the caller
   * starts for that purpose. Due scheduled items are included once the worker
   * appends them on its next wake, including when it is about to call @c fn.
   * @param count   Number of items to dequeue per ordinary background-thread
   * iteration. Defaults to 1. Ignored when scheduled writes are enabled; that
   * worker appends every already-due item, then takes one FIFO item.
   * @param timeout Timeout in microseconds passed to each pop call in the
   * ordinary background loop. 0 means wait indefinitely. Ignored when scheduled
   * writes are enabled; that fn worker waits indefinitely.
   * @param enable_scheduled_writes Opt into deadline-scheduled writes with
   * @c writeAt(). Defaults to @c false, preserving existing behavior. When
   * enabled, one worker starts even if @p fn is empty. On each wake it appends
   * every already-due item to the FIFO before taking the next item. @c read()
   * cannot see a scheduled item before that append. After it, @c read() and a
   * live @p fn share the FIFO. An empty @p fn is valid: due items accumulate in
   * the FIFO until the caller reads them.
   *
   * A not-yet-due item does not block FIFO consumers. Once appended, it is a
   * normal FIFO item, so a later @c write() queues behind it. A later or
   * equal-deadline writeAt() does not wake a wait already aimed at the current
   * head.
   *
   * @throws std::runtime_error if the worker cannot be started.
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
   * An empty @p fn is not a drain. It throws @c std::logic_error before the
   * pop, so the batch stays in the FIFO. This is not the constructor's empty
   * task, which is valid and means no ordinary background worker.
   *
   * @param fn The functor to process the next item popped from the pipe. Must
   * be non-empty.
   *
   * @return The number of items read and processed.
   * @throws std::logic_error if @p fn is empty. Nothing is popped.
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
   * deadline. On the worker's next wake it is appended to the FIFO tail with
   * every other already-due item, whether or not a processing task is live.
   * Until that append, an ordinary @c write() can be consumed first. After the
   * append, a later @c write() queues behind it. A live task then takes FIFO
   * items, so @c read() can also take the appended item. Equal deadlines are
   * appended in submission order. The worker is notified only when this
   * item becomes the new head: the queue was empty, or this deadline is
   * earlier than the previous head. A later or equal deadline does not wake
   * an existing wait.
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
   * @c enable_scheduled_writes set to @c true. On the worker's next wake it is
   * appended to the FIFO tail, whether or not a processing task is live. Until
   * that append, an ordinary @c write() can be consumed first. After the
   * append, a later @c write() queues behind it. Equal deadlines keep
   * submission order. The
   * worker is notified only when this item becomes the new head. A later or
   * equal deadline does not wake an existing wait.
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
   * @return The inbound count captured at the call. Shutdown can wake this
   * wait before that count has been processed, so the value is not proof that
   * every item ran. A discarded scheduled item is not counted as processed.
   * @throws The first exception raised during processing or by the worker.
   */
  auto waitForEmpty() -> uint64_t override;

  /**
   * @brief Shut down now, discarding scheduled items that have not started.
   *
   * Sets the same shutdown flag as @c shutdown(), so later @c write() and
   * @c writeAt() calls fail. Items not yet taken by the worker or appended to
   * the FIFO are destroyed without invoking the processing task. Items already
   * appended are ordinary FIFO items. @c waitForEmpty() is notified before the
   * worker is joined, so a waiter does not block until a future deadline. A
   * callback already running, and FIFO items already accepted, still run to
   * completion. In ordinary mode there is no scheduled queue to discard; the
   * call still rejects later writes, wakes @c waitForEmpty(), and joins any
   * worker.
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

  /**
   * @brief A waiting @c read() resumes when the FIFO is closed.
   *
   * @c shutdown() returns only after an admitted pop has left the queue. The
   * caller is then unwinding the @c std::runtime_error thrown by @c read().
   * Join that thread. Do not @c pthread_cancel it during that unwind: Darwin
   * reports the resulting abort as @c SIGTRAP. libstdc++ cancellation throws
   * @c __forced_unwind and can survive the same race.
   *
   * @return Always @c true.
   */
  auto shutdownUnblocksRead() const -> bool override { return true; }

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
   * In scheduled mode with a live processing task, sets the atomic shutdown
   * flag while holding @c m_mutex, then lets the one worker finish accepted
   * FIFO items and then due scheduled items before shutting down the underlying
   * queue. The join can therefore wait until pending deadlines. Without a
   * processing task, or after a callback failure, it does not wait for a
   * future deadline: the worker stops, items not yet appended are destroyed,
   * and the FIFO is closed. Ordinary mode sets the flag, notifies
   * @c waitForEmpty(), then shuts down the underlying queue to unblock the
   * worker. The notify is required: a waiter already blocked on accounting
   * does not re-read the flag until it is woken. The returned inbound count
   * is not proof that the callback has finished.
   * Closing the FIFO unblocks a @c read() blocked on an empty FIFO. That read
   * then throws; it does not observe the callback exception.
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
        // Decide under the lock so a failure published before the flag cannot
        // still select a deadline drain.
        if (m_hasFn && !m_processing_exception) {
          m_drain_deadlines = true;
        } else {
          m_stop_worker = true;
        }
      }

      m_work_cond.notify_all();
      m_empty_cond.notify_all();
      joinWorker();
      destroyUnmovedScheduledItems();
      QueueType::shutdown();

      return;
    }

    m_shutdown_flag.test_and_set(std::memory_order_release);
    // A waiter already inside m_empty_cond.wait will not see the flag until
    // it is notified. Queue shutdown does not signal this condition variable.
    m_empty_cond.notify_all();

    QueueType::shutdown();

    joinWorker();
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
   * @brief Run the one scheduled worker until it is stopped.
   *
   * The caller holds no pipe lock on entry. Each wake appends already-due
   * scheduled items to the FIFO tail before taking work. With a live @p fn,
   * the next FIFO item is then passed to @p fn. Without @p fn, or after
   * @p fn has failed, the FIFO is not popped. The loop does not block in a
   * queue pop, so shutdown can wake it without closing the FIFO first.
   *
   * @param fn Processing task. Empty when the caller supplied none.
   */
  void scheduledWorkerLoop(const Dmn_Pipe::Task &fn);

  /**
   * @brief Invoke @p fn for one item and account it if the callback returns.
   *
   * @param fn Callback invoked with the item.
   * @param item Item already removed from its queue.
   * @return @c false if the callback failed and the failure was retained.
   */
  auto deliverItem(const Dmn_Pipe::Task &fn, T &&item) -> bool;

  /// @brief Join the worker if it was started and has not been joined.
  void joinWorker();

  /// @brief Destroy scheduled items that have not been taken or appended.
  void destroyUnmovedScheduledItems();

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
  size_t m_count{}; ///< Items whose callback returned. An append is not
                    ///< counted until a later read or callback handles it.
  uint64_t m_submitted_count{}; ///< Accepted writes in scheduled mode.
  std::exception_ptr
      m_processing_exception{};           ///< First processing/worker failure.
  std::atomic_flag m_processing_failed{}; ///< Set when that failure is stored.
  std::atomic_flag m_shutdown_flag{};     ///< Set by either shutdown method.
  bool m_stop_worker{};     ///< Exit without waiting for a future deadline.
  bool m_drain_deadlines{}; ///< Shutdown should wait for deadlines.
  bool m_hasFn{}; ///< @c true when a background processing task was provided.
  bool m_scheduled_writes_enabled{}; ///< Selects the scheduled worker.
}; // class Dmn_Pipe

template <typename T, typename QueueType>
Dmn_Pipe<T, QueueType>::Dmn_Pipe(std::string_view name, Dmn_Pipe::Task fn,
                                 size_t count, long timeout,
                                 bool enable_scheduled_writes)
    : Dmn_Proc{name}, m_hasFn{nullptr != fn},
      m_scheduled_writes_enabled{enable_scheduled_writes} {
  // Scheduled mode always has one worker, so an empty fn is valid: due items
  // are appended for read(). Ordinary mode starts a worker only for fn.
  // Shutdown joins that thread before the FIFO is closed in scheduled mode.
  if (!m_scheduled_writes_enabled && !fn) {
    return;
  }

  const auto execSuccess{exec([this, fn = std::move(fn), count, timeout]() {
    try {
      if (m_scheduled_writes_enabled) {
        scheduledWorkerLoop(fn);

        return;
      }

      while (true) {
        Dmn_Proc::yield();
        readAndProcess(fn, count, timeout);

        if (isShutdown() || hasProcessingFailure()) {
          break;
        }
      }
    }
#if defined(__GLIBCXX__)
    catch (const __cxxabiv1::__forced_unwind &) {
      throw;
    }
#endif
    catch (...) {
      recordProcessingFailure(std::current_exception());
    }
  })};

  if (!execSuccess) {
    throw std::runtime_error("failed to start Dmn_Pipe worker");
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
    m_stop_worker = true;
  }

  discarded.clear();

  // Wake waitForEmpty() before joining. The worker may still be finishing an
  // admitted callback or an item already in the FIFO.
  m_work_cond.notify_all();
  m_empty_cond.notify_all();

  if (!m_scheduled_writes_enabled) {
    // The ordinary worker blocks inside pop. Close the FIFO first so that
    // wait returns, then join.
    QueueType::shutdown();
    joinWorker();

    return;
  }

  joinWorker();
  QueueType::shutdown();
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
  if (!fn) {
    throw std::logic_error("Dmn_Pipe: readAndProcess requires a callback");
  }

  auto dataList{this->pop(count, timeout)};

  size_t processedCount{};

  try {
    for (auto &item : dataList) {
      Dmn_Proc::testcancel();

      fn(std::move_if_noexcept(item));
      ++processedCount;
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
    m_work_cond.notify_all();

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
    m_work_cond.notify_all();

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
    m_work_cond.notify_all();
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
    m_work_cond.notify_all();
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
void Dmn_Pipe<T, QueueType>::scheduledWorkerLoop(const Dmn_Pipe::Task &fn) {
  // Entered with no pipe lock. append_already_due is called only while the
  // loop below holds m_mutex.
  auto append_already_due = [this] {
    // Caller holds m_mutex. Push directly so a failed pipe does not reject an
    // item that writeAt() already accepted. The append is not processing.
    while (!m_scheduled_queue.empty() && m_scheduled_queue.begin()->first <=
                                             std::chrono::steady_clock::now()) {
      const auto deadline{m_scheduled_queue.begin()->first};

      while (!m_scheduled_queue.empty() &&
             m_scheduled_queue.begin()->first == deadline) {
        T item{std::move(m_scheduled_queue.begin()->second)};
        m_scheduled_queue.erase(m_scheduled_queue.begin());

        try {
          QueueType::push(std::move_if_noexcept(item));
        } catch (...) {
          m_scheduled_queue.emplace(deadline, std::move(item));

          throw;
        }
      }
    }
  };

  while (true) {
    Dmn_Proc::testcancel();
    std::optional<T> direct{};

    {
      std::unique_lock<std::mutex> lock(m_mutex);

      while (true) {
        const auto failed{static_cast<bool>(m_processing_exception)};
        const auto call_fn{static_cast<bool>(fn) && !failed};
        const auto due{!m_scheduled_queue.empty() &&
                       m_scheduled_queue.begin()->first <=
                           std::chrono::steady_clock::now()};

        // Append before taking the next FIFO item so a later write cannot
        // pass an already-due item. A discard stop with a live fn does not
        // append; the scheduled queue was already taken. A no-fn or failed
        // stop still appends so read() can drain what is already due.
        if (due && (!m_stop_worker || !call_fn)) {
          append_already_due();
        }

        if (call_fn) {
          if (auto queued{QueueType::popNoWait()}) {
            direct.emplace(std::move_if_noexcept(*queued));

            break;
          }
        }

        if (m_stop_worker || (isShutdown() && !m_drain_deadlines) ||
            (isShutdown() && failed)) {
          return;
        }

        if (isShutdown() && m_scheduled_queue.empty()) {
          return;
        }

        if (m_scheduled_queue.empty()) {
          m_work_cond.wait(lock);
        } else {
          // Copy before unlocking. wait_until reads the time_point again after
          // the wait, and shutdown may already have destroyed this node.
          const auto deadline{m_scheduled_queue.begin()->first};
          m_work_cond.wait_until(lock, deadline);
        }
      }
    }

    if (direct && !deliverItem(fn, std::move(*direct))) {
      // The failure is retained. Keep appending already-due items until
      // shutdown stops the worker.
      continue;
    }
  }
}

template <typename T, typename QueueType>
auto Dmn_Pipe<T, QueueType>::deliverItem(const Dmn_Pipe::Task &fn,
                                         T &&item) -> bool {
  try {
    fn(std::move_if_noexcept(item));
  }
#if defined(__GLIBCXX__)
  catch (const __cxxabiv1::__forced_unwind &) {
    throw;
  }
#endif
  catch (...) {
    recordProcessingFailure(std::current_exception());

    return false;
  }

  {
    std::lock_guard<std::mutex> lock(m_mutex);

    ++m_count;
  }

  m_empty_cond.notify_all();

  return true;
}

template <typename T, typename QueueType>
void Dmn_Pipe<T, QueueType>::joinWorker() {
  if (isJoinable()) {
    static_cast<void>(Dmn_Proc::wait());
  }
}

template <typename T, typename QueueType>
void Dmn_Pipe<T, QueueType>::destroyUnmovedScheduledItems() {
  ScheduledQueue discarded{};

  {
    std::lock_guard<std::mutex> lock(m_mutex);

    discarded.swap(m_scheduled_queue);
  }

  discarded.clear();
}

} // namespace dmn

#endif // DMN_PIPE_HPP_
