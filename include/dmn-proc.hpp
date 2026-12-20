/**
 * Copyright © 2025 - 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-proc.hpp
 * @brief Lightweight RAII wrapper around native pthread functionality.
 *
 * Overview
 * --------
 * This header declares Dmn_Proc, a small object-oriented wrapper that
 * encapsulates a pthread and executes a user-provided callable
 * (std::function<void()>) in a separate thread. Instead of varying behaviour
 * through inheritance, Dmn_Proc accepts a task (functor/closure) that the
 * thread runs — this encourages composition over inheritance and reduces the
 * proliferation of subclasses.
 *
 * Key characteristics and expectations
 * ------------------------------------
 * - RAII: the destructor cancels and joins a still-running worker. The task
 *   must reach a cancellation point, or that join waits. Call
 *   Dmn_Proc::yield() or Dmn_Proc::testcancel() in a long-running loop.
 * - Cancellation is deferred. stopExec() is pthread_cancel followed by join.
 *   Do not cancel a thread that is already unwinding a C++ exception. Join
 *   it. On Darwin that cancel aborts and is reported as SIGTRAP. libstdc++
 *   cancellation throws __cxxabiv1::__forced_unwind; let it propagate. It is
 *   not a task failure to catch and store.
 * - A queue pop woken by shutdown does not throw just because the queue
 *   closed. It returns what remains, or nothing. Dmn_Pipe's worker calls
 *   readAndProcess(), not read(). After that pop it sees the shutdown flag
 *   and returns. It does not take read()'s throw. An external caller of
 *   read() does: after the same empty pop, read() throws std::runtime_error.
 *   That caller is not the pipe worker. Pipe shutdown joins only its worker.
 *   Join the external reader. Do not pthread_cancel it during that throw.
 *   In scheduled-write mode the pipe worker never calls read() or
 *   readAndProcess(). It leaves its own loop when shutdown stops it.
 * - An exception that escapes the task terminates the process unless the
 *   capture policy was selected. wait() then rethrows it after the join. A
 *   task that catches and records the exception returns normally, so wait()
 *   does not rethrow it. The pipe worker does that if it enters pop after the
 *   queue is already closed. That is not the blocked-pop path above.
 *
 * Design pattern
 * --------------
 * Command - Implements a variant of the Command design pattern, allowing
 *           clients to submit parameterized requests encapsulated as
 *           std::function<void()> tasks executed by the thread.
 * Bridge - Abstracts the underlying threading implementation from the client.
 * Decorator - Provides an alternative to subclassing for adding additional
 *             responsibilities to the thread object or object that inherits
 *             the Dmn_Proc, a degenerated decorator.
 * Strategy - The provided callback functor serves as a mechanism for strategy
 *            design pattern to varying the functionalities for the thread.
 *
 * Note on mutex cleanup macros
 * The macros below wrap pthread_cleanup_push/pop for the common pattern of
 * unlocking a mutex in cleanup handlers. They are convenience macros and rely
 * on the presence of dmn::cleanupFuncToUnlockPthreadMutex.
 */

#ifndef DMN_PROC_HPP_
#define DMN_PROC_HPP_

#include <atomic>
#include <exception>
#include <functional>
#include <pthread.h>
#include <string>
#include <string_view>
#include <thread>

/**
 * @brief Macro wrapper around @c pthread_cleanup_push.
 *
 * Registers a cleanup handler to be called when the current thread is
 * cancelled or when @c DMN_PROC_CLEANUP_POP is executed.  Arguments are
 * forwarded verbatim to @c pthread_cleanup_push.
 */
#define DMN_PROC_CLEANUP_PUSH(...) pthread_cleanup_push(__VA_ARGS__)

/**
 * @brief Macro wrapper around @c pthread_cleanup_pop.
 *
 * Pops the most recently pushed cleanup handler.  If the argument is
 * non-zero, the handler is also executed.  Arguments are forwarded
 * verbatim to @c pthread_cleanup_pop.
 */
#define DMN_PROC_CLEANUP_POP(...) pthread_cleanup_pop(__VA_ARGS__)

namespace dmn {

/**
 * @brief Cleanup function used with pthread_cleanup_push/pop.
 * Expects a pointer to a pthread_mutex_t and unlocks it.
 *
 * This function is declared here so it can be used with the macros above
 * and with pthread_cleanup_push/pop in implementation files.
 *
 * @param arg Pointer to a pthread_mutex_t to be unlocked (void* per pthread
 * API)
 */
void cleanupFuncToUnlockPthreadMutex(void *arg);

/**
 * @brief A small RAII-style wrapper around pthreads that runs a user-provided
 * task (@c std::function<void()>) in a new thread.
 *
 * Behaviour details:
 * - Construct with an optional name and/or task. The name is stored for
 *   diagnostic purposes (no threading name APIs are invoked here).
 * - exec(): start the thread and run the given task (or the previously-set
 *   task from the constructor). Returns true on successful start.
 * - wait(): join the thread, blocking until it completes. Returns true if
 *   the join succeeded; throws if no thread is running or joining fails.
 *   By default, an uncaught task exception terminates the process.
 *   The optional capture policy stores it and rethrows it from wait().
 * - stopExec(): cancel the running thread with pthread_cancel, then join it.
 *   The destructor uses this. The task must reach a cancellation point.
 * - ExceptionPolicy defaults to kTerminate. An exception that escapes the
 *   task then terminates the process. With kCaptureAndRethrowFromWait,
 *   wait() rethrows it after the join. A task that catches and records the
 *   exception returns normally, so wait() does not rethrow that failure.
 *
 * Cancellation and a woken pop:
 * - Cancellation is deferred and cooperative. A task that never reaches a
 *   cancellation point makes stopExec() and the destructor wait indefinitely.
 *   Call Dmn_Proc::yield() or Dmn_Proc::testcancel() in a long-running loop.
 * - Do not cancel a thread that is already unwinding a C++ exception. Join
 *   it. pthread_cancel during that unwind aborts, and Darwin reports the
 *   abort as SIGTRAP. libstdc++ represents a successful cancellation as
 *   __cxxabiv1::__forced_unwind. That exception must keep propagating. It is
 *   not a task failure.
 * - Shutdown of a queue wakes a blocked pop. The pop itself does not throw
 *   merely because the queue closed. It returns the items still present, or
 *   none. Dmn_Pipe's own worker is a Dmn_Proc task that calls
 *   readAndProcess(), not read(). After the woken pop, that task sees the
 *   pipe shutdown flag and returns. It does not take the throw from read().
 *   In scheduled-write mode that worker does not call read() or
 *   readAndProcess() at all. It leaves its own loop when shutdown stops it.
 * - An external caller blocked in read() is not that worker. After the same
 *   empty pop, read() throws std::runtime_error. Pipe shutdown joins only
 *   its worker, after the admitted pop has left the queue. The caller must
 *   join the external reader. Do not pthread_cancel that reader while the
 *   exception is unwinding.
 * - If the pipe worker enters pop after the queue is already closed, the
 *   inflight gate throws. The worker catches and records that exception, so
 *   the task returns and wait() does not rethrow it. That is a different
 *   path from the woken pop, and it is not read()'s throw.
 *
 * Thread-safety:
 * - State, task, and native thread-handle access is not internally
 *   synchronized. Callers must ensure lifecycle operations do not overlap and
 *   that each operation happens-before the next one. This may be done by
 *   handing control between caller threads with external synchronization; a
 *   single OS thread is not required. Do not replace the task until the worker
 *   has been joined or destroy the object concurrently with another
 *   operation. Destruction stops and joins a running worker. The worker ID
 *   accessor is synchronized independently. Derived classes must stop the
 *   worker before destroying members accessed by its task. State accessed by
 *   both the task and callers needs its own synchronization.
 */
class Dmn_Proc {
  /**
   * @brief Lifecycle state of a @c Dmn_Proc instance.
   */
  enum class State {
    kUnknown, ///< Invalid / post-destruction state.
    kNew,     ///< Constructed but no task assigned yet.
    kReady,   ///< Task assigned; ready to be started via exec().
    kRunning, ///< Thread is running; task is executing.
  };

public:
  /**
   * @brief Backend-neutral identifier for a worker thread.
   */
  using ThreadId = std::thread::id;

  /**
   * @brief Callable executed by the worker.
   */
  using Task = std::function<void()>;

  /**
   * @brief Policy for reporting exceptions thrown by the worker task.
   */
  enum class ExceptionPolicy {
    kTerminate, ///< Preserve legacy behavior and terminate the process.
    kCaptureAndRethrowFromWait ///< Store the exception and rethrow from wait().
  };

  /**
   * @brief Construct a Dmn_Proc.
   *
   * @param name Human-readable name for diagnostics/logging.
   * @param fnc Optional task to run when exec() is called. If not provided,
   * a task must be provided to exec().
   * @param exceptionPolicy How exceptions from the worker task are handled.
   * Defaults to @c kTerminate to preserve legacy behavior. An exception the
   * task catches and records is not delivered here.
   */
  explicit Dmn_Proc(
      std::string_view name, const Dmn_Proc::Task &fnc = {},
      ExceptionPolicy exceptionPolicy = ExceptionPolicy::kTerminate);

  /**
   * @brief Cancel and join a still-running worker.
   *
   * No-throw. The task must reach a cancellation point. Do not destroy this
   * object to stop a thread that is unwinding a C++ exception: that cancel
   * aborts, and Darwin reports it as @c SIGTRAP. Join that thread first.
   * Destruction cancels this worker only. It does not join an external
   * reader blocked in @c read().
   */
  virtual ~Dmn_Proc() noexcept;

  Dmn_Proc(const Dmn_Proc &obj) = delete;
  Dmn_Proc &operator=(const Dmn_Proc &obj) = delete;
  Dmn_Proc(Dmn_Proc &&obj) = delete;
  Dmn_Proc &operator=(Dmn_Proc &&obj) = delete;

  /**
   * @brief Execute the provided task in a new asynchronous thread.
   *
   * If fnc is empty, the previously-set task (from constructor or setTask)
   * will be used. Returns true on successful thread creation.
   *
   * @param fnc Optional task to run in the new thread.
   *
   * @return true if the thread was started successfully.
   */
  auto exec(const Dmn_Proc::Task &fnc = {}) -> bool;

  /**
   * @brief Wait (join) for the asynchronous thread to finish.
   *
   * If configured with @c ExceptionPolicy::kCaptureAndRethrowFromWait, an
   * exception that escaped the task is rethrown after the thread is joined
   * and the process returns to the ready state. An exception the task caught
   * and recorded is not rethrown here. Cancellation is not that exception:
   * @c __forced_unwind keeps propagating and is not stored for this call.
   *
   * @return True if the thread was joined successfully.
   * @throws The captured task exception when using the capture policy.
   */
  auto wait() -> bool;

  /**
   * @brief Whether an execution still requires joining.
   *
   * Lifecycle operations and this query must be externally serialized.
   */
  [[nodiscard]] auto isJoinable() const -> bool;

  /**
   * @brief Deliver @p signo to the running worker, or probe it when @p signo
   * is 0.
   *
   * A positive @p signo is queued for that worker only, so another thread
   * cannot consume it. Zero does not queue a signal: it asks whether that
   * worker can still be targeted. The probe is true while the task is
   * running. After the task returns, Linux may still report true until join;
   * macOS reports false once the thread has exited. Both report false after
   * join. A negative @p signo is a caller error.
   *
   * Intended as a wakeup immediately followed by @c wait() on the same caller.
   * Do not overlap it with destruction or with another lifecycle operation.
   *
   * @param signo Signal number to queue, or 0 to probe the worker.
   * @return @c true if a positive signal was queued, or if a zero probe can
   * still target the worker. @c false if the worker is not running or the
   * probe or send fails.
   */
  auto sendSignal(int signo) -> bool;

  /**
   * @brief Return the current or most recently started worker's identifier.
   *
   * The identifier is empty before the first worker starts and remains
   * available after it exits, until another worker starts. Its type is
   * independent of the underlying thread implementation.
   */
  [[nodiscard]] auto getThreadId() const -> ThreadId;

  /**
   * @brief Voluntarily yield execution to allow other threads to run and to
   * create a cooperative cancellation point. Call this inside long-running
   * loops if you expect the thread to be cancellable in a timely manner.
   */
  static void yield();

  /**
   * @brief Voluntarily test if the current thread has a pending cancellation
   * request.
   *
   * This is a deferred cancellation point: if a cancellation request is
   * pending, the thread is terminated at this call site rather than
   * asynchronously.
   */
  static void testcancel();

protected:
  /**
   * @brief Return the current lifecycle state of this Dmn_Proc.
   *
   * @return The current @c State enum value.
   */
  auto getState() const -> Dmn_Proc::State;

  /**
   * @brief Set a lifecycle state and return the previous state.
   *
   * This operation is not atomic; callers must serialize access to the process
   * state, as described by the class thread-safety contract.
   *
   * @param state The new state to set.
   * @return The previous @c State value before the transition.
   */
  auto setState(Dmn_Proc::State state) -> Dmn_Proc::State;

  /**
   * @brief Assign the task that will be executed when exec() is called.
   *
   * The process must be in @c kNew or @c kReady state. After a successful
   * assignment the state transitions to @c kReady.
   *
   * @param fnc The task function to assign. Must be a valid (non-empty)
   * callable.
   */
  void setTask(Dmn_Proc::Task fnc);

  /**
   * @brief Start the underlying pthread and transition to @c kRunning state.
   *
   * @return @c true if the thread was created successfully, @c false otherwise.
   * @throws std::runtime_error if the process is not in @c kReady state.
   */
  auto runExec() -> bool;

  /**
   * @brief Cancel the running thread and wait for it to terminate.
   *
   * If the thread is not currently running, this is a no-op and returns
   * @c true immediately. This is @c pthread_cancel followed by @c wait().
   * Do not call it on a thread that is already unwinding a C++ exception.
   * Join that thread instead. On Darwin the cancel aborts and is reported
   * as @c SIGTRAP. A pipe's external @c read(), after shutdown wakes an
   * empty pop, is that case. The pipe worker is not: its woken pop does not
   * throw, and pipe shutdown joins it without cancelling it.
   *
   * @return @c true if the thread was stopped (or was not running).
   * @throws std::runtime_error if cancellation or joining fails.
   * @throws The captured task exception when using
   * @c ExceptionPolicy::kCaptureAndRethrowFromWait. A task that caught and
   * recorded the exception does not make this call rethrow it.
   */
  auto stopExec() -> bool;

  /**
   * @brief Static thread-entry trampoline passed to pthread_create.
   *
   * Invokes the stored task with POSIX's default deferred cancellation.
   *
   * @param context Pointer to the owning @c Dmn_Proc instance.
   * @return Always @c nullptr.
   */
  static auto runFnInThreadHelper(void *context) -> void *;

  const std::string m_name{}; ///< Human-readable name for diagnostics/logging.
  Dmn_Proc::Task m_fnc{};     ///< Task to execute in the thread.
  Dmn_Proc::State m_state{};  ///< Current lifecycle state of this object.
  pthread_t m_th{};           ///< Native pthread handle.
  Dmn_Proc::ExceptionPolicy
      m_exception_policy{};       ///< Worker exception behavior.
  std::exception_ptr m_failure{}; ///< Worker failure handed to the joiner.
  std::atomic_bool m_cancel_requested{}; ///< Fallback for pthread runtimes
                                         ///< without a distinct unwind type.
  std::atomic<ThreadId> m_thread_id{};
}; // class Dmn_Proc

} // namespace dmn

#endif // DMN_PROC_HPP_
