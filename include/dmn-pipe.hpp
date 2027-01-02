/**
 * Copyright © 2025 - 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-pipe.hpp
 * @brief Dmn_Pipe: a FIFO pipe with non-blocking writers, optional background
 * processing, and opt-in deadline-scheduled writes.
 *
 * What this object is
 * -------------------
 * Dmn_Pipe<T, QueueType> is one FIFO, the Dmn_Io read/write interface, and at
 * most one Dmn_Proc worker. It never starts a second thread. write() enqueues
 * and returns. It does not wait for the item to be processed. read(),
 * readAndProcess(), or a constructor task takes the next FIFO item.
 *
 * Who takes the next FIFO item
 * ----------------------------
 * There are two ways. Pick one. They are not two background threads.
 *
 * 1. The caller blocks in read() or readAndProcess(). Those calls do not
 *    start a thread.
 * 2. A processing task passed to the constructor starts the one worker.
 *    Ordinary mode: that worker loops on readAndProcess(fn).
 *    Scheduled mode: that worker does not call readAndProcess(). Each wake
 *    is the two steps under "Scheduled writes" below.
 *
 * An empty task is valid. Without scheduled writes, no worker starts. Items
 * stay in the FIFO until some caller reads them. With scheduled writes, the
 * worker still starts, so it can move due items into that FIFO. If the worker
 * cannot be started, construction throws.
 *
 * Scheduled writes
 * ----------------
 * Pass enable_scheduled_writes to opt in. write() still enters the FIFO.
 * writeAt() stores the item in m_scheduled_queue, a std::multimap ordered by
 * steady_clock deadline. Equal deadlines keep submission order. A not-yet-due
 * item stays in that multimap. read() cannot see it until the worker appends
 * it to the FIFO.
 *
 * The worker sleeps until the earliest deadline, or until a FIFO write or a
 * new earliest deadline arrives. A later or equal-deadline writeAt() does not
 * wake a wait that is already aimed at the current head.
 *
 * Each pass of that worker, not one pass for the whole queue:
 * 1. While holding the pipe mutex, append every already-due item to the FIFO
 *    tail, in deadline and submission order. This happens whether or not fn
 *    is live. A concurrent write() cannot split that set or pass it. A
 *    discard stop with a live fn skips this append: those items were already
 *    removed.
 * 2. Still holding that mutex, if fn is live and has not failed, take one
 *    FIFO item with a non-blocking pop. If one is there, drop the mutex and
 *    call fn. The callback does not run under the lock. When fn returns, the
 *    worker starts another pass immediately. It does not drain the FIFO
 *    inside one callback or under one lock. If more items remain, the next
 *    pass takes the next one without sleeping.
 * 3. If there is no fn, or fn has failed, still append already-due items into
 *    the FIFO, but do not pop them. read() or readAndProcess() takes the item.
 *    The worker keeps looping, so a later deadline is appended when it becomes
 *    due. shutdown() in either state appends what is already due, then stops.
 *    A not-yet-due item is destroyed, not appended.
 *
 * After the append, read() and a live fn share that one FIFO. The worker
 * takes at most one item per pass. While fn is running the mutex is released,
 * so read() can take the next item, including one just appended.
 *
 * The worker sleeps only when a pass finds no FIFO item to take and nothing
 * is due yet. With no fn, or after fn has failed, it does not take FIFO
 * items, so it can sleep while the FIFO still holds them. It then waits for
 * a write, a new earliest deadline, or the current head deadline. There is
 * no bulk timeout.
 *
 * Order around that append:
 * - Items already in the FIFO stay ahead of the newly due items.
 * - Items written while fn is running also stay ahead until the next pass.
 *   The append happens at the start of a pass, not during the callback.
 * - After the append, a later write() queues behind those due items.
 *
 * The constructor count and timeout apply only to the ordinary worker loop.
 * The scheduled worker ignores them.
 *
 * Failure
 * -------
 * A callback exception is kept and never cleared. Destroy the pipe and create
 * another. It is not reusable.
 *
 * After that failure is published:
 * - The worker stops calling fn.
 * - write() throws std::runtime_error and does not enqueue. That throw is
 *   not the callback exception. waitForEmpty() still rethrows the original
 *   failure.
 * - writeAt() does the same when scheduled writes are enabled. Otherwise it
 *   still throws std::logic_error.
 * - waitForEmpty() rethrows the original failure on every later call. It does
 *   not wait for a leftover FIFO item to be drained.
 * - The failure does not close the FIFO. read() can still drain a leftover.
 *   In scheduled mode the worker keeps appending already-due items and does
 *   not call fn, so read() can drain those too.
 * - A not-yet-due item stays in the multimap until its deadline, or until
 *   shutdown drops it.
 * - A bulk pop drops items from that pop that were not yet passed to fn.
 *
 * read() and readAndProcess()
 * ---------------------------
 * read() blocks until the next FIFO item is available and returns it in an
 * engaged optional. Shutdown is not std::nullopt. If shutdown closes the FIFO
 * before an item is available, read() throws std::runtime_error. That is not
 * a callback exception.
 *
 * The ordinary worker does not take that throw. It calls readAndProcess(),
 * not read(). A pop woken by shutdown returns what is left, or nothing, and
 * does not throw. The worker then sees the shutdown flag and returns.
 * shutdown() joins that worker. The scheduled worker does not call read().
 * It polls with a non-blocking pop and does not throw on shutdown.
 *
 * An external caller blocked in read() is a different thread. After the same
 * empty pop, read() throws. Join that reader yourself. Do not pthread_cancel
 * it while that exception is unwinding. Darwin reports that abort as SIGTRAP.
 *
 * readAndProcess(fn) blocks the same way, then calls fn before updating
 * m_count. It does not start a thread. If fn throws, the successful prefix is
 * counted, the rest of that pop is dropped, and the exception is kept and
 * rethrown to this caller. An empty readAndProcess() callback throws
 * std::logic_error before the pop, so the batch stays in the FIFO. An empty
 * constructor task is a different, valid case.
 *
 * Bulk read(count, timeout) and readAndProcess(fn, count, timeout) read only
 * the FIFO:
 * 1. If the FIFO already has at least count items, return or process exactly
 *    count items now.
 * 2. If it has fewer:
 *    - timeout == 0: wait until count items are available. Zero means wait
 *      forever.
 *    - timeout > 0: wait up to that many microseconds, measured from the
 *      first blocking wait in the call. If time runs out, return or process
 *      whatever is available, or none if the FIFO is still empty.
 *
 * If shutdown has already closed the FIFO, these reads throw
 * std::runtime_error instead of returning an empty result.
 *
 * write(const T&) copies into the FIFO. write(T&&) moves when the move
 * constructor is noexcept, and copies otherwise. In scheduled mode either
 * write counts as accepted work and wakes the worker.
 *
 * waitForEmpty()
 * --------------
 * It waits until the snapshot taken at the call has been popped and a
 * callback has returned, unless shutdown or a retained exception ends the
 * wait first. The return is the processed prefix of that snapshot:
 * min(m_count, snapshot). It equals the snapshot only when processing caught
 * up. Shutdown can make it 0. A retained exception is rethrown instead, and
 * no count is returned.
 *
 * The snapshot is not the same in both modes.
 * - Scheduled mode: every accepted write() and writeAt() at the call. write()
 *   is already in the FIFO. writeAt() stays in the deadline multimap until
 *   its deadline. A discarded writeAt() was accepted into this snapshot, but
 *   it is not in the returned count: it was destroyed without calling fn.
 * - Ordinary mode: the pop count returned by the queue's waitForEmpty(). That
 *   equals accepted writes only when the queue wait ended because the FIFO
 *   was empty. If queue shutdown woke that wait first, items still in the
 *   FIFO are not in the snapshot. This call then waits for callbacks to cover
 *   that pop count, and returns only the prefix that has returned.
 *
 * When a scheduled deadline arrives, the worker moves the item onto the FIFO
 * tail. That append is not processing. It does not advance m_count, and it
 * does not unblock this wait. m_count advances only after a callback returns:
 * readAndProcess(), which read() uses, or the worker delivering one item.
 * With no constructor
 * task, the append still happens. The wait stays blocked until a caller reads
 * the item, or until shutdown or a retained exception ends it.
 *
 * Either shutdown method can wake this wait before that work has finished.
 * Both set the shutdown flag and notify this waiter before joining the worker.
 * Ordinary shutdown() does that before it closes the FIFO.
 *
 * A retained callback exception is checked before that return. waitForEmpty()
 * rethrows it immediately, even if shutdown is also set. It does not wait for
 * a leftover FIFO item. read() can still drain that leftover.
 *
 * Shutdown
 * --------
 * shutdown() joins the worker when one exists. Destruction calls shutdown(),
 * not shutdownDiscardingScheduled(). Callers must not overlap shutdown calls.
 *
 * Ordinary mode:
 * - Set the shutdown flag, notify waitForEmpty(), then close the FIFO.
 *   Closing the FIFO unblocks a waiting pop and rejects later pushes.
 * - The worker is in readAndProcess(). The woken pop does not throw. The
 *   worker returns, and shutdown() joins it.
 * - An external read() throws after that empty pop. Join that reader. Do not
 *   cancel it during the throw.
 *
 * Scheduled mode, live task, no failure yet:
 * - Stop accepting write() and writeAt().
 * - Keep the worker. As each deadline arrives it appends due items, then
 *   delivers FIFO items to fn. The join can therefore wait through pending
 *   deadlines.
 * - Close the FIFO only after that join.
 *
 * Scheduled mode, no task, or after a callback failure:
 * - Do not wait for a future deadline.
 * - Do not wait for an external reader before closing the FIFO.
 * - Stop the worker, destroy items not yet appended, then close the FIFO.
 * - The caller still joins that external reader after shutdown() returns.
 *
 * shutdownDiscardingScheduled() destroys scheduled items that have not been
 * appended, wakes waitForEmpty() immediately, and still finishes a callback
 * that is already running plus FIFO items already accepted, including items
 * already appended.
 *
 * Locks
 * -----
 * Ordinary mode uses two mutexes. The queue mutex covers push and pop. The
 * pipe mutex covers m_count, the retained exception, and the check that
 * rejects write() after that exception. write() takes the pipe mutex first
 * and holds it across push(), so a failure cannot be published between the
 * check and the enqueue. The worker's pop() releases the queue mutex before
 * readAndProcess() takes the pipe mutex. It must not hold the queue mutex and
 * then lock the pipe: write() already holds the pipe mutex while waiting for
 * the queue, and that opposite order deadlocks.
 *
 * Scheduled mode: the pipe mutex also protects the deadline multimap, the
 * accepted-write count, worker wakeups, and the checks that reject write()
 * and writeAt() after shutdown or a retained failure. The worker may hold
 * that mutex across a FIFO push or non-blocking pop. It releases it before
 * calling fn.
 *
 * The FIFO has its own shutdown flag. Setting the pipe flag does not by
 * itself reject the worker's non-blocking FIFO polls. A queue in-flight guard
 * must use the queue flag, not the pipe flag.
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
 * The file comment is the full contract. This is the short form.
 *
 * A FIFO item is taken in one of two ways. They are not two threads.
 * @c read() and @c readAndProcess() block the caller and do not start a
 * thread. A constructor task starts one worker. Ordinary mode loops on
 * @c readAndProcess(fn). Scheduled mode does not.
 *
 * @c enable_scheduled_writes starts that same worker even when the task is
 * empty. @c writeAt() stores the item by deadline. Each pass appends every
 * already-due item, then, if @c fn is live, takes one FIFO item, drops the
 * mutex, and calls @c fn. When @c fn returns, the next pass starts at once if
 * another item is waiting. It sleeps only when a pass finds no FIFO item to
 * take and nothing is due. Without a task it can sleep while the FIFO still
 * holds items. @c read() shares that FIFO after the append. Without a task,
 * or after @c fn has failed, the worker does not pop. A later or equal-deadline
 * @c writeAt() does not wake a wait aimed at the current head. @c writeAt()
 * without scheduled writes throws @c std::logic_error.
 *
 * A callback exception is kept. @c waitForEmpty() rethrows it immediately,
 * even if FIFO items remain. Later @c write() throws @c std::runtime_error
 * and does not enqueue. That rejection is not the callback exception. @c
 * read() can still drain leftovers. The pipe is not reusable.
 *
 * @c waitForEmpty() returns the processed prefix of its snapshot, not every
 * item accepted at the call. Shutdown can make that 0. A callback exception
 * is rethrown and no count is returned. Scheduled mode snapshots accepted
 * writes. Ordinary mode snapshots the queue pop count, which can already
 * omit items still in the FIFO if queue shutdown woke that wait.
 *
 * Ordinary @c shutdown() sets the flag, notifies @c waitForEmpty(), then
 * closes the FIFO. The worker's woken pop does not throw. An external
 * @c read() does, after the empty pop. Join that reader. Do not
 * @c pthread_cancel it during the unwind: Darwin reports that
 * abort as @c SIGTRAP. Scheduled @c shutdown() with a live task waits through
 * pending deadlines. Without a task, or after a failure, it does not. It
 * stops the worker, drops items not yet appended, and closes the FIFO.
 * Destruction calls @c shutdown(), not @c shutdownDiscardingScheduled().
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
   * @param fn      Optional processing task. Empty is valid. Without scheduled
   * writes, an empty task starts no thread: the caller must block in @c read()
   * or @c readAndProcess(). With scheduled writes, the worker still starts and
   * appends due items for those same callers. A non-empty task is called for
   * each FIFO item the worker takes.
   * @param count   Number of items to dequeue per ordinary background-thread
   * iteration. Defaults to 1. Ignored when scheduled writes are enabled. That
   * worker appends every already-due item, then takes one FIFO item if @p fn
   * is live.
   * @param timeout Timeout in microseconds passed to each pop call in the
   * ordinary background loop. 0 means wait indefinitely. Ignored when scheduled
   * writes are enabled. That worker waits for the next deadline or a wake, not
   * for this timeout.
   * @param enable_scheduled_writes Opt into deadline-scheduled writes with
   * @c writeAt(). Defaults to @c false, preserving existing behavior. When
   * enabled, one worker starts even if @p fn is empty. On each wake it appends
   * every already-due item to the FIFO, then takes the next item if @p fn is
   * live. @c read()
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
   * @brief Destroy the pipe by calling @c shutdown().
   *
   * Joins the worker when one exists. Does not join or cancel an external
   * reader blocked in @c read().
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
   *       an empty vector. That empty vector is a timeout, not shutdown.
   *       Shutdown throws @c std::runtime_error instead.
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
   * This call moves `item` into the FIFO when the move constructor is noexcept,
   * and copies otherwise. In scheduled-write mode it wakes the background
   * worker and counts as accepted work for @c waitForEmpty().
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
   * @brief Wait until this call's snapshot is processed, or stop early.
   *
   * The return is the processed prefix of the snapshot taken at the call:
   * how many of those items have had a callback return. It equals the
   * snapshot only when processing caught up. Shutdown can make it 0. A
   * retained exception is rethrown and no count is returned.
   *
   * Scheduled mode snapshots accepted @c write() and @c writeAt() calls.
   * Moving a due @c writeAt() item onto the FIFO is not processing and does
   * not unblock this wait. A discarded scheduled item was accepted into that
   * snapshot, but it is not in the returned count. Ordinary mode first calls
   * the queue's @c waitForEmpty(). That snapshot is the queue pop count. It
   * equals accepted writes only when the queue wait ended because the FIFO
   * was empty. This call then waits until @c m_count covers that pop count,
   * unless shutdown or a retained exception wakes it.
   *
   * Either shutdown method notifies this wait before joining. Ordinary
   * @c shutdown() does that before closing the FIFO.
   * @c shutdownDiscardingScheduled() wakes this wait when it is called.
   * A processing exception is checked first and rethrown, in both modes,
   * even if FIFO or scheduled items remain. Later calls rethrow the same
   * exception. A blocked @c read() is not told about the failure;
   * @c shutdown() closes the queue and wakes that read with
   * @c std::runtime_error. The rejection thrown by a later @c write() is not
   * the callback exception.
   *
   * Producers must be externally coordinated when callers require the
   * snapshot to include every write in a larger logical operation.
   *
   * @return The processed prefix of this call's snapshot. Scheduled mode:
   * accepted writes whose callbacks have returned. Ordinary mode: queue pops
   * from that call whose callbacks have returned. Shutdown can make this 0.
   * A discarded scheduled item is not included.
   * @throws The first exception raised during processing or by the worker.
   * No count is returned.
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
   * completion. In ordinary mode there is no scheduled queue to discard. The
   * call still rejects later writes, wakes @c waitForEmpty(), closes the FIFO
   * so a blocked pop returns, then joins any worker.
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
   * This is the external reader, not the pipe worker. The ordinary worker calls
   * @c readAndProcess(). A pop woken by shutdown returns empty and does not
   * throw. @c read() throws @c std::runtime_error after that empty pop. The
   * scheduled worker does not call @c read().
   * @c shutdown() returns after the admitted pop has left the queue. Join the
   * reader. Do not @c pthread_cancel it during that unwind: Darwin reports
   * the abort as @c SIGTRAP. libstdc++ cancellation throws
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
   * Ordinary mode sets the flag, notifies @c waitForEmpty(), then closes the
   * FIFO. The notify is required: a waiter already blocked on accounting does
   * not re-read the flag until it is woken. Closing the FIFO unblocks a pop.
   * The pipe worker is in @c readAndProcess(), so that pop does not throw and
   * the worker returns. An external @c read() throws @c std::runtime_error
   * after the empty pop. That throw is not a callback exception. Join that
   * reader. This method does not.
   *
   * Scheduled mode with a live task sets the flag under @c m_mutex, then lets
   * the worker append due items as their deadlines arrive and deliver FIFO
   * items to @c fn. The join can wait until pending deadlines. The FIFO is
   * closed after the join. Without a task, or after a callback failure, it
   * does not wait for a future deadline or an external reader: the worker
   * stops, items not yet appended are destroyed, and the FIFO is closed.
   *
   * A later call is a no-op, including a call after
   * @c shutdownDiscardingScheduled(). Callers must not overlap shutdown
   * calls. @c Dmn_Proc lifecycle operations are not synchronized.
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
   * The caller holds no pipe lock on entry. Each pass appends already-due
   * scheduled items to the FIFO tail, then takes at most one FIFO item. With
   * a live @p fn, that item is passed to @p fn after the mutex is released.
   * When @p fn returns, the next pass starts immediately if another FIFO item
   * is waiting. The worker sleeps only when a pass finds nothing to take and
   * nothing is due. Without @p fn, or after @p fn has failed, the FIFO is not
   * popped, so the worker can sleep while the FIFO still holds items. The
   * loop does not block in a queue pop, so shutdown can wake it without
   * closing the FIFO first.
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

    // Always the processed prefix of this call's snapshot. Shutdown can wake
    // the wait before m_count catches up; do not report those items as done.
    const auto processed{static_cast<uint64_t>(m_count)};
    return processed < inbound_count ? processed : inbound_count;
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

  // Same rule as scheduled mode: processed prefix of this call's snapshot.
  // Here the snapshot is the queue pop count, not every accepted write.
  const auto processed{static_cast<uint64_t>(m_count)};
  return processed < inbound_count ? processed : inbound_count;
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
      // shutdown stops the worker. Do not pop the FIFO on later passes.
      continue;
    }

    // fn returned, or this pass had nothing to deliver. Loop again. Another
    // waiting FIFO item is taken without sleeping. Sleep only inside the
    // locked section, when the FIFO is empty and nothing is due.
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
