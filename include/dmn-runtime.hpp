/**
 * Copyright © 2025 - 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-runtime.hpp
 * @brief Runtime manager for centralized signal handling and asynchronous jobs.
 *
 * Overview
 * --------
 * Dmn_Runtime_Manager is a process-wide singleton that blocks a fixed set of
 * POSIX signals, waits for them on a dedicated thread, and runs jobs and
 * signal-handler hooks on one asynchronous thread.
 *
 * Key Responsibilities
 * --------------------
 * - **Singleton lifecycle**: Inherits Dmn_Singleton. createInstance() calls
 *   runPriorToCreateInstance() once, before the object is constructed.
 *   Masking in the constructor is too late: the Dmn_Async base may already
 *   have started its thread.
 * - **Signal handling**: The blocked set is SIGALRM, SIGINT, SIGTERM,
 *   SIGQUIT, SIGHUP, and SIGUSR1. pthread_sigmask applies it to the thread
 *   that first creates the singleton. Threads created afterward inherit the
 *   mask. Threads that already exist do not. No API adds a signal to the
 *   block set or the wait set, before or after creation.
 *   registerSignalHandlerHook() stores a callback only. A hook runs only
 *   when the signal-wait thread receives that signal. SIGUSR1 is the
 *   shutdown wake and is never dispatched to hooks.
 * - **Job scheduling**: Immediate jobs go to the high, medium, or low queue.
 *   Each executor turn selects at most one job, preferring higher priority
 *   over work already in the scheduler. Timed jobs are steady_clock time
 *   points in a min-heap. SIGALRM moves due jobs onto an immediate queue.
 * - **Waiting**: enterMainLoop() blocks the caller until exitMainLoop().
 *   The waiter uses sigwait on Apple and sigtimedwait elsewhere.
 *
 * Thread-Safety and Signal-Safety
 * --------------------------------
 * - SIG_BLOCK is additive on the creating thread, but only the fixed set is
 *   copied into the wait mask. Signals blocked earlier stay blocked and are
 *   not waited on.
 * - Singleton initialization uses std::call_once.
 * - The signal-wait thread consumes the raw signal and posts hook execution
 *   to the asynchronous thread. Hooks and jobs do not run inside an
 *   async-signal handler.
 *
 * Usage Summary
 * -------------
 * - Call Dmn_Singleton::createInstance() before spawning other threads.
 * - Register hooks with registerSignalHandlerHook(). Only SIGALRM, SIGINT,
 *   SIGTERM, SIGQUIT, and SIGHUP are observed. SIGUSR1 is not dispatched.
 * - Enqueue work with addJob() or addTimedJob().
 * - From a job coroutine, co_await waitFor(fn) to run a blocking fn on a
 *   worker while other jobs use the runtime thread.
 * - Call enterMainLoop(), and stop it with exitMainLoop().
 *
 * Implementation Notes
 * --------------------
 * - The public API and templates are in this header. The platform timer
 *   implementation is in src/dmn-runtime.cpp.
 * - The constructor registers internal SIGTERM and SIGINT hooks that call
 *   exitMainLoop(), and a SIGALRM hook that promotes due timed jobs.
 * - addJob() starts the executor when the main loop is active and the job
 *   count was zero. enterMainLoop() starts it when jobs are already pending.
 * - runRuntimeJobExecutor() posts one execRuntimeJobInternal() turn. A
 *   yield (co_await std::suspend_always{}) is resumed on a later turn, not
 *   in the same call. co_await waitFor(fn) is different: fn runs on a
 *   Dmn_Proc, the job leaves the runnable stack, and other jobs run until
 *   fn finishes.
 * - exitMainLoop() wakes the waiter with thread-directed SIGUSR1, joins it,
 *   then disarms the timer.
 * - The timer is armed for the earliest due job and rearmed when that due
 *   time changes. A due time that is not in the future is scheduled 10
 *   microseconds ahead.
 */

#ifndef DMN_RUNTIME_HPP_
#define DMN_RUNTIME_HPP_

#include "dmn-runtime-task.hpp"

#include "dmn-async.hpp"
#include "dmn-blockingqueue-lf.hpp"
#include "dmn-blockingqueue-mt.hpp"
#include "dmn-proc.hpp"
#include "dmn-singleton.hpp"

#include <array>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <concepts>
#include <coroutine>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <pthread.h>
#include <queue>
#include <stack>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace dmn {

/**
 * @brief Monotonic clock used for all timed-job scheduling.
 */
using Clock = std::chrono::steady_clock;

/**
 * @brief Absolute time point expressed in terms of Clock.
 */
using TimePoint = Clock::time_point;

/**
 * @brief Integer type for whole-second components of timer durations.
 */
using SecInt = int64_t;

/**
 * @brief Integer type for nanosecond components of timer durations.
 */
using NSecInt = std::chrono::nanoseconds::rep;

/**
 * @brief A unit of work scheduled and executed by @c Dmn_Runtime_Manager.
 *
 * @details
 * Each job carries:
 *  - @c m_priority : @c kHigh, @c kMedium, or @c kLow for client jobs.
 *                    @c kSched is an internal sentinel, not a priority
 *                    accepted by @c addJob() or @c addTimedJob().
 *  - @c m_fnc      : Coroutine-returning callable. A @c void callable passed
 *                    to @c addJob() or @c addTimedJob() is wrapped so it
 *                    returns @c Dmn_Runtime_Task.
 *  - @c m_due      : Absolute @c steady_clock time at which a timed job
 *                    becomes eligible. Immediate jobs leave it unset.
 *  - @c m_onErrorFnc : Optional callable invoked when creating or running
 *                    @c m_fnc fails. It receives an @c exception_ptr&.
 */
struct Dmn_Runtime_Job {
  using FncType = std::function<void(const Dmn_Runtime_Job &j)>;
  using TaskFncType = std::function<Dmn_Runtime_Task(const Dmn_Runtime_Job &j)>;
  using OnErrorFncType = std::function<void(std::exception_ptr &)>;

  enum class Priority : int { kSched = 0, kHigh = 1, kMedium, kLow };

  Priority m_priority{Priority::kMedium}; ///< Scheduling priority for this job.
  TaskFncType m_fnc{}; ///< Coroutine-returning callable that performs the work.
  TimePoint m_due{};   ///< Absolute time after which the job may execute.
  OnErrorFncType
      m_onErrorFnc{}; ///< Optional handler called when @c m_fnc throws.
};

/**
 * @brief Strict-weak-ordering comparator for @c Dmn_Runtime_Job used by
 * the timed-job min-heap.
 *
 * Places the job with the earliest (smallest) @c m_due at the top of a
 * @c std::priority_queue so it is executed first.
 */
struct TimedJobComparator {
  bool operator()(const Dmn_Runtime_Job &a, const Dmn_Runtime_Job &b) const {
    return a.m_due > b.m_due;
  }
};

/**
 * @brief Concept that checks whether invoking @p F with @p Args returns
 * either @c void or @c Dmn_Runtime_Task.
 *
 * @tparam F    The callable type to check.
 * @tparam Args Argument types with which @p F is invoked.
 */
template <typename F, typename... Args>
concept IsStrictJobFnc = requires(F &&f, Args &&...args) {
  {
    std::invoke(std::forward<F>(f), std::forward<Args>(args)...)
  } -> std::same_as<void>;
} || requires(F &&f, Args &&...args) {
  {
    std::invoke(std::forward<F>(f), std::forward<Args>(args)...)
  } -> std::same_as<Dmn_Runtime_Task>;
};

/**
 * @brief Concept that checks whether @p F is a valid job callable accepting a
 * single @c const @c Dmn_Runtime_Job& argument.
 *
 * Satisfied when @p F can be invoked with @c const @c Dmn_Runtime_Job& and
 * returns either @c void or @c Dmn_Runtime_Task.
 *
 * @tparam F The callable type to validate.
 */
template <typename F>
concept IsValidJobFnc = IsStrictJobFnc<F, const Dmn_Runtime_Job &>;

namespace detail {
// Platform-specific timer implementation.
struct Dmn_Runtime_Manager_Impl;

/**
 * @brief Allocate the platform timer and leave it disarmed.
 *
 * Ownership of the returned object transfers to the caller, which must pass
 * it to Dmn_Runtime_Manager_Impl_destroy().
 *
 * @return Owning pointer to the new implementation.
 *
 * @throws std::runtime_error if the platform timer cannot be created or
 * disarmed.
 */
auto Dmn_Runtime_Manager_Impl_create() -> Dmn_Runtime_Manager_Impl *;

/**
 * @brief Disarm the timer, delete it when one exists, and free the object.
 *
 * @param impl_ptr Address of the implementation pointer. On return, the
 * pointed-to pointer is null. Exceptions during disarm are ignored so
 * destruction can finish.
 */
void Dmn_Runtime_Manager_Impl_destroy(Dmn_Runtime_Manager_Impl **) noexcept;

/**
 * @brief Arm SIGALRM at an absolute @c steady_clock time point.
 *
 * A null implementation pointer is ignored. A due time that is not in the
 * future is scheduled 10 microseconds ahead so the timer is not disarmed.
 *
 * @param tp Absolute monotonic time point at which SIGALRM should fire.
 */
void Dmn_Runtime_Manager_Impl_setNextTimerAt(Dmn_Runtime_Manager_Impl *,
                                             TimePoint tp);

/**
 * @brief Arm SIGALRM after @p sec seconds and @p nsec nanoseconds.
 *
 * A zero value disarms the timer. The implementation pointer must not be
 * null. Where POSIX timers are unavailable, @p nsec is truncated to
 * microseconds.
 *
 * @param sec Whole seconds until SIGALRM fires.
 * @param nsec Additional nanoseconds until SIGALRM fires.
 */
void Dmn_Runtime_Manager_Impl_setNextTimer(Dmn_Runtime_Manager_Impl *,
                                           SecInt sec, NSecInt nsec);
} // namespace detail

/**
 * @brief Singleton runtime for POSIX signal handling and job scheduling.
 *
 * Inherits @c Dmn_Singleton for lifecycle and privately inherits @c Dmn_Async
 * so jobs and signal hooks run on one internal asynchronous thread.
 *
 * Public API:
 *  - addJob(): enqueue immediate work on the high, medium, or low queue.
 *  - addTimedJob(): record an absolute @c steady_clock due time and arm
 *    SIGALRM for the earliest due job.
 *  - registerSignalHandlerHook() / clearSignalHandlerHook(): append or clear
 *    client hooks. Registration does not block a signal or add it to the
 *    wait set.
 *  - enterMainLoop() / exitMainLoop(): start the signal waiter and block the
 *    caller until shutdown is requested.
 *
 * The runtime blocks SIGALRM, SIGINT, SIGTERM, SIGQUIT, SIGHUP, and SIGUSR1
 * on the creating thread before construction. Threads created afterward
 * inherit that mask. Threads that already exist do not, and no API extends
 * the set. SIGUSR1 wakes the signal waiter and is not delivered to hooks.
 */
template <template <class> class QueueType = Dmn_BlockingQueue_Mt>
class Dmn_Runtime_Manager
    : public Dmn_Singleton<Dmn_Runtime_Manager<QueueType>>,
      private Dmn_Async<QueueType> {

  friend class Dmn_Singleton<Dmn_Runtime_Manager<QueueType>>;

public:
  using SignalHandlerHook = std::function<void(int signo)>;

  virtual ~Dmn_Runtime_Manager() noexcept;

  Dmn_Runtime_Manager(const Dmn_Runtime_Manager &obj) = delete;
  Dmn_Runtime_Manager &operator=(const Dmn_Runtime_Manager &obj) = delete;
  Dmn_Runtime_Manager(Dmn_Runtime_Manager &&obj) = delete;
  Dmn_Runtime_Manager &operator=(Dmn_Runtime_Manager &&obj) = delete;

  /**
   * @brief Enqueue a job for immediate execution at @p priority.
   *
   * Accepts a callable that takes @c const @c Dmn_Runtime_Job& and returns
   * either @c void or @c Dmn_Runtime_Task. A @c void callable is wrapped.
   * If the main loop is active and no immediate job is already pending, this
   * starts the executor. If the loop is not active, the job waits until
   * enterMainLoop().
   *
   * @param fnc Callable satisfying @c IsValidJobFnc.
   * @param priority @c kHigh, @c kMedium, or @c kLow. The default is
   * @c kMedium.
   * @param onErrorFnc Optional handler for an exception thrown by @p fnc
   * or by the coroutine it returns.
   *
   * @throws std::runtime_error if @p priority is not one of those three
   * values. @c kSched is rejected.
   */
  template <typename F>
    requires IsValidJobFnc<F>
  void addJob(
      F &&fnc,
      Dmn_Runtime_Job::Priority priority = Dmn_Runtime_Job::Priority::kMedium,
      Dmn_Runtime_Job::OnErrorFncType onErrorFnc = {});

  /**
   * @brief Schedule a job to become immediate after @p duration.
   *
   * The due time is @c steady_clock::now() plus @p duration, captured on the
   * calling thread. The min-heap insert and timer arm run on the asynchronous
   * thread. When SIGALRM fires, each due job is submitted through addJob(),
   * so @p priority must be @c kHigh, @c kMedium, or @c kLow.
   *
   * @tparam F Callable satisfying @c IsValidJobFnc.
   * @tparam Rep Numerator of the duration ratio.
   * @tparam Period Denominator of the duration ratio.
   * @param fnc Callable to run once the job is due.
   * @param duration Delay before the job is eligible.
   * @param priority Queue used once the job is due. The default is
   * @c kMedium.
   * @param onErrorFnc Optional handler for an exception thrown by @p fnc
   * or by the coroutine it returns.
   */
  template <typename F, class Rep, class Period>
    requires IsValidJobFnc<F>
  void addTimedJob(
      F &&fnc, std::chrono::duration<Rep, Period> duration,
      Dmn_Runtime_Job::Priority priority = Dmn_Runtime_Job::Priority::kMedium,
      Dmn_Runtime_Job::OnErrorFncType onErrorFnc = {});

  /**
   * @brief Awaitable that runs a blocking callable off the runtime thread.
   *
   * Produced by @c waitFor(). The callable is not started in
   * @c await_suspend. That function only marks the coroutine as waiting and
   * arms the work. The scheduler, after @c resume() returns, parks the job
   * and then starts a @c Dmn_Proc. Starting it earlier would let completion
   * race the park.
   *
   * @tparam R Return type of the callable.
   * @tparam F Callable type. Invoked with no arguments on the worker.
   */
  template <typename R, typename F> class WaitForAwaiter {
  public:
    /**
     * @brief Bind the awaitable to the runtime that will park the job.
     *
     * @param runtime Runtime whose asynchronous thread is executing the job.
     * @param fn Callable to run on a worker. Moved from.
     */
    WaitForAwaiter(Dmn_Runtime_Manager *runtime, F &&fn)
        : m_runtime{runtime}, m_fn{std::move(fn)} {}

    /**
     * @brief Always suspend. The callable is never run inline.
     *
     * Running it here would block the runtime thread, which is the case this
     * awaitable exists to avoid.
     */
    auto await_ready() const noexcept -> bool { return false; }

    /**
     * @brief Mark the job waiting and arm @p fn. Do not start the worker.
     *
     * @param handle Coroutine the scheduler is resuming. Must be a runtime
     * job running on the asynchronous thread.
     *
     * @throws std::logic_error if this is not the runtime asynchronous thread.
     * The job is then not parked. @c co_await reports the exception.
     */
    void await_suspend(
        std::coroutine_handle<Dmn_Runtime_Task::promise_type> handle) {
      if (m_runtime == nullptr || !m_runtime->isRunInAsyncThread()) {
        throw std::logic_error(
            "waitFor must be co_awaited from a job on the runtime thread");
      }

      handle.promise().m_suspendKind =
          Dmn_Runtime_Task::promise_type::SuspendKind::kWait;
      auto result{m_result};
      // The invocation may be move-only. Dmn_Proc stores std::function, which
      // requires a copyable target. Apple Clang also has no
      // std::move_only_function. One shared owner keeps the body move-only
      // while the wrapper passed to the worker stays copyable.
      auto body{[fn = std::move(m_fn), result]() mutable {
        try {
          if constexpr (std::is_void_v<R>) {
            std::move(fn)();
          } else {
            result->value = std::move(fn)();
          }
        } catch (...) {
          result->error = std::current_exception();
        }
      }};
      auto invocation{std::make_shared<decltype(body)>(std::move(body))};
      m_runtime->armWait([invocation]() { (*invocation)(); });
    }

    /**
     * @brief Return the callable's result, or rethrow its exception.
     *
     * Called on the runtime thread after the worker has finished and the
     * scheduler has resumed this job. The result is published before the
     * completion is posted, so it is visible here.
     *
     * @return The value returned by the callable. Nothing when @c R is void.
     * @throws Whatever the callable threw, unchanged.
     */
    auto await_resume() -> R {
      if (m_result->error) {
        std::rethrow_exception(m_result->error);
      }

      if constexpr (!std::is_void_v<R>) {
        return std::move(*m_result->value);
      }
    }

  private:
    struct Result {
      using Value = std::conditional_t<std::is_void_v<R>, std::monostate,
                                       std::optional<R>>;
      Value value{};
      std::exception_ptr error{};
    };

    Dmn_Runtime_Manager *m_runtime{}; ///< Runtime that parks and resumes.
    F m_fn{};                         ///< Blocking work. Not run on the
                                      ///< runtime thread.
    std::shared_ptr<Result> m_result{
        std::make_shared<Result>()}; ///< Filled by the worker before resume.
  };

  /**
   * @brief Run @p fn on a worker and suspend this job until it finishes.
   *
   * This is the cooperative wait. Use it from a job that returned
   * @c Dmn_Runtime_Task:
   * @code
   * co_await runtime->waitFor([] {
   *   // pipe read, lock, or other blocking call
   *   return 1;
   * });
   * @endcode
   *
   * @p fn runs on a @c Dmn_Proc, not on the runtime thread. The job is taken
   * off the runnable stack, so a waiting high job does not block medium or
   * low work. A later turn resumes the same coroutine at its original
   * priority when @p fn returns. The worker does not resume the coroutine.
   *
   * This is not a yield. @c co_await @c std::suspend_always{} stays runnable
   * and is posted again at once. A blocking call written directly in the job
   * still stalls every priority. Put that call in @p fn.
   *
   * Do not call @c waitFor from a signal hook or from outside a job. Do not
   * @c addExecTaskWithWait or join a @c Dmn_Proc from the job itself: the
   * waiter and the scheduler are the same thread.
   *
   * Destroying the runtime joins an in-flight worker and drops the parked
   * coroutine without resuming it. The worker is joined, not cancelled, so a
   * pipe @c read() that throws is not combined with @c pthread_cancel.
   *
   * @tparam F Callable invoked with no arguments on the worker.
   * @param fn Blocking work. Moved into the awaitable.
   * @return Awaitable whose @c co_await result is @p fn's return value.
   *
   * @throws std::logic_error from @c co_await if this is not the runtime
   * thread. An exception thrown by @p fn is rethrown at the @c co_await.
   */
  template <typename F> auto waitFor(F &&fn) {
    using R = std::invoke_result_t<std::decay_t<F>>;

    return WaitForAwaiter<R, std::decay_t<F>>{this, std::forward<F>(fn)};
  }

  /**
   * @brief Clear client hooks registered for @p signo.
   *
   * Internal hooks, including the default SIGINT, SIGTERM, and SIGALRM
   * handlers, are left in place. The clear is posted to the asynchronous
   * thread and does not change the signal mask.
   *
   * @param signo POSIX signal number whose client hooks should be cleared.
   */
  void clearSignalHandlerHook(int signo);

  /**
   * @brief Start the signal-wait thread and block until exitMainLoop().
   *
   * If jobs are already pending, the executor is started before this wait.
   * Job and hook callbacks still run on the asynchronous thread, not on
   * the caller. A default SIGINT or SIGTERM hook calls exitMainLoop().
   *
   * @throws std::runtime_error if the loop is entered again before exit, or
   * if the signal-wait thread fails to start. A failed start leaves the
   * loop marked entered.
   */
  void enterMainLoop();

  /**
   * @brief Unblock enterMainLoop() and stop the signal waiter.
   *
   * May be called from any thread, including a hook running on the
   * asynchronous thread. Do not call it from a raw async-signal handler:
   * it joins the waiter and disarms the timer.
   *
   * The first call wakes the waiter with thread-directed SIGUSR1, joins
   * that thread, then disarms the timer. Later calls only notify waiters.
   * The enterMainLoop() that is blocked returns after this call. A later
   * enterMainLoop() starts a new loop.
   */
  void exitMainLoop();

  /**
   * @brief Return true when the caller is the singleton asynchronous thread.
   *
   * Returns false until that thread has published its id. Publication is the
   * first task posted by the constructor, so a check made before that task
   * runs is false even on the asynchronous thread.
   */
  auto isRunInAsyncThread() -> bool;

  /**
   * @brief Append a client hook invoked when the waiter receives @p signo.
   *
   * The hook is stored on the asynchronous thread and runs there, not in a
   * raw signal handler. This call does not block @p signo and does not add
   * it to the wait set. Hooks for signals other than SIGALRM, SIGINT,
   * SIGTERM, SIGQUIT, and SIGHUP are retained but never invoked. SIGUSR1 is
   * in the wait set, but the waiter consumes it as the shutdown wake and
   * does not dispatch a hook. SIGKILL and SIGSTOP cannot be caught.
   *
   * Client hooks for one signal run in registration order, before the
   * internal hook for that signal.
   *
   * @param signo POSIX signal number.
   * @param hook Callback invoked with @p signo. The runtime does not catch
   * exceptions thrown by @p hook.
   */
  void registerSignalHandlerHook(int signo, SignalHandlerHook &&hook);

protected:
  Dmn_Runtime_Manager();

  /**
   * @brief Block the fixed runtime signal set on the calling thread.
   *
   * Called once by createInstance(), on whichever thread wins
   * std::call_once, before the singleton is constructed. The set is
   * SIGALRM, SIGINT, SIGTERM, SIGQUIT, SIGHUP, and SIGUSR1. Callers must
   * create the instance before spawning threads that should inherit the
   * mask. Threads that already exist are not updated. Masking in the
   * constructor would be too late because the Dmn_Async base may already
   * have started its thread.
   *
   * pthread_sigmask(SIG_BLOCK) is additive, so signals already blocked on
   * this thread stay blocked, but they are not copied into the wait set.
   * There is no parameter for extending the set. SIGUSR1 is forced to
   * SIG_DFL so a directed wake is not discarded.
   *
   * @throws std::runtime_error if sigaction() or pthread_sigmask() fails.
   */
  static void runPriorToCreateInstance();

private:
  /**
   * @brief Wrap a job in a coroutine task and add it to the scheduler context.
   */
  void addRuntimeJobToCoroutineSchedulerContext(Dmn_Runtime_Job &&job);

  template <typename F>
    requires IsValidJobFnc<F>
  auto createJobTaskFnc(F &&fnc) -> Dmn_Runtime_Job::TaskFncType;

  /**
   * @brief Clear all registered hooks for @p signo from the internal map.
   */
  void clearSignalHandlerHookInternal(int signo);

  /**
   * @brief Select at most one queued job, then resume scheduler work.
   *
   * Prefers a higher-priority queued job over a job already in the
   * scheduler. Does not dequeue another job of the same or lower priority
   * while one is yielded. A job parked in waitFor is not yielded: it is not
   * on the stack, so lower jobs may run. Must run on the asynchronous thread.
   */
  void execRuntimeJobInternal();

  /**
   * @brief Invoke client hooks for @p signo, then the internal hook.
   *
   * Must run on the asynchronous thread. Client hooks run in registration
   * order. An exception from a hook is not caught here.
   */
  void execSignalHandlerHookInternal(int signo);

  /**
   * @brief Insert @p hook into the internal map for @p signo.
   */
  void registerSignalHandlerHookInternal(int signo, SignalHandlerHook &&hook);

  /**
   * @brief Resume the top scheduled task once.
   *
   * @return True when that task completed and was removed. False when it
   * suspended and remains scheduled for a later executor turn.
   */
  auto runRuntimeCoroutineScheduler() -> bool;

  /**
   * @brief Record a waitFor callable. Do not start its worker.
   *
   * Called from await_suspend on the asynchronous thread, still inside
   * resume(). The scheduler starts the worker only after the job has been
   * removed from the runnable stack.
   *
   * @param work Type-erased callable that publishes its result before return.
   */
  void armWait(std::function<void()> work);

  /**
   * @brief Park the top job and start the armed wait worker.
   *
   * The job stays in m_jobs_count. It is not runnable, so a waiting high job
   * no longer blocks a medium or low dequeue. The worker is joined, not
   * cancelled, when the runtime is destroyed.
   */
  void parkWaitingJob();

  /**
   * @brief Post completion of wait @p id back onto the asynchronous thread.
   *
   * The worker calls this after the callable has published its result. The
   * completion joins thread teardown only, then makes the parked job ready
   * at its original priority. It does not resume the coroutine itself.
   *
   * @param id Identifier assigned when the job was parked.
   */
  void completeWait(std::uint64_t id);

  /**
   * @brief Move a ready wait of @p priority onto the scheduler stack.
   *
   * Does not call the job's original function. The parked coroutine is
   * resumed by the following scheduler turn.
   *
   * @param priority Priority queue to take from.
   * @return True when a ready wait was adopted.
   */
  auto adoptReadyWait(Dmn_Runtime_Job::Priority priority) -> bool;

  /**
   * @brief Whether a job other than a still-blocked wait can run.
   *
   * True when the stack, a ready-wait deque, or a not-yet-parked queued job
   * has work. A parked wait is counted in m_jobs_count and m_waitingCount,
   * so it does not by itself keep the executor spinning.
   */
  auto hasRunnableWorkBesidesWaits() -> bool;

  /**
   * @brief Whether the top coroutine suspended in waitFor.
   */
  auto isTopWaiting() -> bool;

  /**
   * @brief Join parked wait workers and drop their coroutines.
   *
   * Used from the destructor. Workers are joined, not cancelled. A parked
   * coroutine is not resumed.
   */
  void abandonParkedWaits();

  /**
   * @brief Entry point for the job executor coroutine loop.
   */
  void runRuntimeJobExecutor();

  /**
   * @brief Arm SIGALRM after @p sec seconds and @p nsec nanoseconds.
   *
   * A zero value disarms the timer. Must not be called with a null
   * implementation pointer.
   */
  void setNextTimer(SecInt sec, NSecInt nsec);

  /**
   * @brief Arm SIGALRM at the absolute time point @p tp.
   *
   * A due time that is not in the future is scheduled 10 microseconds ahead.
   * A null implementation pointer is ignored.
   */
  void setNextTimerAt(TimePoint tp);

  std::unique_ptr<Dmn_Proc>
      m_signalWaitProc{}; ///< Dedicated thread waiting for runtime signals.
  sigset_t m_mask{};      ///< Wait set copied from s_processSignalMask. Used
                          ///< by sigwait or sigtimedwait; not reapplied to
                          ///< threads.
  std::unordered_map<int, SignalHandlerHook>
      m_signal_handler_hooks{}; ///< Internal (runtime-managed) signal handler
                                ///< hooks.
  std::unordered_map<int, std::vector<SignalHandlerHook>>
      m_signal_handler_hooks_external{}; ///< Client-registered signal handler
                                         ///< hooks.

  QueueType<Dmn_Runtime_Job> m_highQueue{}; ///< Queue for high-priority jobs.
  QueueType<Dmn_Runtime_Job> m_lowQueue{};  ///< Queue for low-priority jobs.
  QueueType<Dmn_Runtime_Job>
      m_mediumQueue{}; ///< Queue for medium-priority jobs.

  std::priority_queue<Dmn_Runtime_Job, std::vector<Dmn_Runtime_Job>,
                      TimedJobComparator>
      m_timedQueue{}; ///< Min-heap of deferred timed jobs ordered by @c m_due.

  std::atomic_flag
      m_main_enter_flag{}; ///< Set when enterMainLoop() is entered.
  std::atomic_flag
      m_main_exit_flag{}; ///< Set when exitMainLoop() is requested.
  std::atomic_flag m_sched_enter_flag{}; ///< Not set or read.
  std::atomic_flag m_shutdown_flag{}; ///< Set when shutdown has been initiated.

  std::atomic<std::size_t>
      m_jobs_count{}; ///< Immediate jobs queued or held by the scheduler.
                      ///< Timed jobs are counted only after they are due.

  std::stack<Dmn_Runtime_Job>
      m_sched_job{}; ///< Jobs currently driven by the coroutine scheduler.
  std::stack<Dmn_Runtime_Task>
      m_sched_task{}; ///< Tasks paired one-to-one with m_sched_job.

  /**
   * @brief One job removed from the runnable stack for a waitFor call.
   *
   * The task owns the coroutine frame. Destroying this object without
   * resuming the task destroys that frame. The worker is joined before
   * that happens.
   */
  struct ParkedWait {
    Dmn_Runtime_Job job{};   ///< Priority used when it becomes ready.
    Dmn_Runtime_Task task{}; ///< Suspended coroutine. Not resumed
                             ///< by the worker.
    std::unique_ptr<Dmn_Proc> worker{}; ///< Thread running the blocking call.
  };

  std::mutex m_waitMutex{}; ///< Guards the parked-wait map and ready deques.
  std::unordered_map<std::uint64_t, ParkedWait>
      m_parkedWaits{}; ///< Jobs blocked in waitFor, keyed by id.
  std::array<std::deque<std::uint64_t>, 4>
      m_readyWaits{}; ///< Completed waits waiting to be adopted, by priority.
  std::optional<std::function<void()>>
      m_pendingWait{}; ///< Armed by await_suspend, consumed by parkWaitingJob.
                       ///< Copyable wrapper around the move-only wait body.
  std::uint64_t m_nextWaitId{};     ///< Next parked-wait identifier.
  std::size_t m_waitingCount{};     ///< Parked waits whose callable has not
                                    ///< finished. Not a reason to repost.
  std::atomic<bool> m_waitClosed{}; ///< Set in the destructor. In-flight
                                    ///< waits are joined and not resumed.

  detail::Dmn_Runtime_Manager_Impl
      *m_pimpl{}; ///< Platform-specific PIMPL (owned by this object).

  std::thread::id
      m_asyncThreadId{}; ///< Thread ID of the singleton asynchronous context.

  inline static sigset_t s_processSignalMask{}; ///< Fixed block and wait set.
                                                ///< Applied with
                                                ///< pthread_sigmask to the
                                                ///< creating thread; not a
                                                ///< process-wide mask.

  // Thread-directed shutdown wake. SIGALRM cannot be used: a process-wide
  // alarm can be disarmed or discarded by SIG_IGN, and macOS has no
  // sigtimedwait to bound that wait. Threads created after the mask is
  // applied block this signal. The waiter consumes it and does not dispatch
  // a hook.
  static constexpr int kSignalWaitWakeSignal{SIGUSR1};
}; // class Dmn_Runtime_Manager

template <template <class> class QueueType>
Dmn_Runtime_Manager<QueueType>::Dmn_Runtime_Manager()
    : Dmn_Singleton<Dmn_Runtime_Manager<QueueType>>{},
      Dmn_Async<QueueType>{"Dmn_Runtime_Manager"},
      m_mask{Dmn_Runtime_Manager::s_processSignalMask} {
  this->addExecTask([this]() { m_asyncThreadId = std::this_thread::get_id(); });

  // Internal hooks run on the asynchronous thread after client hooks for the
  // same signal. SIGTERM and SIGINT request loop exit. SIGALRM promotes due
  // timed jobs and rearms for the next earliest due time.
  m_signal_handler_hooks[SIGTERM] = [this]([[maybe_unused]] int signo) -> void {
    this->exitMainLoop();
  };

  m_signal_handler_hooks[SIGINT] = [this]([[maybe_unused]] int signo) -> void {
    this->exitMainLoop();
  };

  m_signal_handler_hooks[SIGALRM] = [this]([[maybe_unused]] int signo) -> void {
    assert(isRunInAsyncThread());

    if (m_timedQueue.empty()) {
      return;
    }

    const TimePoint &tp = std::chrono::steady_clock::now();
    while (!m_timedQueue.empty()) {
      const auto &job = m_timedQueue.top();
      if (tp >= job.m_due) {
        this->addJob(job.m_fnc, job.m_priority, job.m_onErrorFnc);

        m_timedQueue.pop();
      } else {
        this->setNextTimerAt(job.m_due);

        break;
      }
    }
  };

  // Create the platform timer last, after the internal hooks are installed.
  m_pimpl = detail::Dmn_Runtime_Manager_Impl_create();
}

template <template <class> class QueueType>
Dmn_Runtime_Manager<QueueType>::~Dmn_Runtime_Manager() noexcept try {
  m_shutdown_flag.test_and_set(std::memory_order_release);
  m_waitClosed.store(true, std::memory_order_release);

  exitMainLoop();
  abandonParkedWaits();

  assert(m_main_exit_flag.test(std::memory_order_acquire));
  assert(!m_main_enter_flag.test(std::memory_order_acquire));

  if (m_pimpl) {
    detail::Dmn_Runtime_Manager_Impl_destroy(&m_pimpl);
  }

  // Drain queued work only after the timer is released. Each job's coroutine
  // frame must be destroyed before this object is. A wait started while
  // draining is joined and dropped, not resumed.
  this->waitForEmpty();
  abandonParkedWaits();
} catch (...) {
  // The destructor is noexcept, so a throw during cleanup is swallowed.
  return;
}

template <template <class> class QueueType>
template <typename F>
  requires IsValidJobFnc<F>
void Dmn_Runtime_Manager<QueueType>::addJob(
    F &&fnc, Dmn_Runtime_Job::Priority priority,
    Dmn_Runtime_Job::OnErrorFncType onErrorFnc) {
  Dmn_Runtime_Job rjob{.m_priority = priority,
                       .m_fnc =
                           std::move(createJobTaskFnc(std::forward<F>(fnc))),
                       .m_onErrorFnc = std::move(onErrorFnc)};

  switch (priority) {
  case Dmn_Runtime_Job::Priority::kHigh:
    m_highQueue.push(std::move(rjob));
    break;

  case Dmn_Runtime_Job::Priority::kMedium:
    m_mediumQueue.push(std::move(rjob));
    break;

  case Dmn_Runtime_Job::Priority::kLow:
    m_lowQueue.push(std::move(rjob));
    break;

  default:
    throw std::runtime_error(
        "Error: invalid priority, only kHigh, kMedium and kLow is allowed");
  }

  if (m_jobs_count.fetch_add(1) == 0 &&
      m_main_enter_flag.test(std::memory_order_acquire)) {
    this->runRuntimeJobExecutor();
  }
}

template <template <class> class QueueType>
template <typename F, class Rep, class Period>
  requires IsValidJobFnc<F>
void Dmn_Runtime_Manager<QueueType>::addTimedJob(
    F &&fnc, std::chrono::duration<Rep, Period> duration,
    Dmn_Runtime_Job::Priority priority,
    Dmn_Runtime_Job::OnErrorFncType onErrorFnc) {
  Dmn_Runtime_Job rjob{.m_priority = priority,
                       .m_fnc =
                           std::move(createJobTaskFnc(std::forward<F>(fnc))),
                       .m_due = std::chrono::steady_clock::now() + duration,
                       .m_onErrorFnc = std::move(onErrorFnc)};

  // Insert and arm on the asynchronous thread. The due time was captured
  // above, on the calling thread.
  this->addExecTask([this, rjob = std::move(rjob)]() {
    assert(isRunInAsyncThread());

    this->m_timedQueue.push(std::move(rjob));
    this->setNextTimerAt(this->m_timedQueue.top().m_due);
  });
}

/**
 * @brief Add the given job to the coroutine scheduler context so it can be
 * picked up and executed as a coroutine task.
 *
 * Must be called from the asynchronous thread. If @c m_fnc throws, the
 * optional error callback runs and the exception is then rethrown. The job
 * is not left on the scheduler stack in that case.
 *
 * @param job Job to schedule. Its @c m_fnc produces the coroutine task.
 */
template <template <class> class QueueType>
void Dmn_Runtime_Manager<QueueType>::addRuntimeJobToCoroutineSchedulerContext(
    Dmn_Runtime_Job &&job) {
  assert(isRunInAsyncThread());
  assert(this->m_sched_job.size() == this->m_sched_task.size());

  try {
    auto task{job.m_fnc(job)};
    this->m_sched_task.push(std::move(task));
    this->m_sched_job.push(std::move(job));
  } catch (...) {
    if (job.m_onErrorFnc) {
      std::exception_ptr ep{std::current_exception()};

      job.m_onErrorFnc(ep);
    }

    throw;
  }

  assert(this->m_sched_job.size() == this->m_sched_task.size());
}

template <template <class> class QueueType>
void Dmn_Runtime_Manager<QueueType>::clearSignalHandlerHook(int signo) {
  this->addExecTask(
      [this, signo]() { this->clearSignalHandlerHookInternal(signo); });
}

template <template <class> class QueueType>
void Dmn_Runtime_Manager<QueueType>::clearSignalHandlerHookInternal(int signo) {
  assert(isRunInAsyncThread());

  auto it{m_signal_handler_hooks_external.find(signo)};
  if (m_signal_handler_hooks_external.end() != it) {
    it->second.clear();
  }
}

/**
 * @brief Wrap a user-supplied callable in a @c Dmn_Runtime_Job::TaskFncType.
 *
 * If @p fnc already returns @c Dmn_Runtime_Task it is used directly; if it
 * returns @c void it is wrapped in a trivial coroutine adapter.
 *
 * @tparam F A callable satisfying @c IsValidJobFnc.
 * @param  fnc The callable to wrap.
 * @return A @c TaskFncType that can be stored in a @c Dmn_Runtime_Job.
 */
template <template <class> class QueueType>
template <typename F>
  requires IsValidJobFnc<F>
auto Dmn_Runtime_Manager<QueueType>::createJobTaskFnc(F &&fnc)
    -> Dmn_Runtime_Job::TaskFncType {
  Dmn_Runtime_Job::TaskFncType taskFnc{};

  if constexpr (std::is_invocable_r_v<Dmn_Runtime_Task, F,
                                      const Dmn_Runtime_Job &>) {
    // Already returns Dmn_Runtime_Task: store it unchanged.
    taskFnc = std::forward<F>(fnc);
  } else {
    // Returns void: wrap it in a coroutine that completes immediately.
    taskFnc = [f = std::forward<F>(fnc)](
                  const Dmn_Runtime_Job &j) mutable -> Dmn_Runtime_Task {
      f(j);
      co_return;
    };
  }

  return taskFnc;
}

/**
 * @brief Select at most one queued job, then drive the scheduler once.
 *
 * If the scheduler stack is empty, the highest non-empty queue is used.
 * A yielded high-priority job blocks every dequeue. A yielded
 * medium-priority job yields only to a queued high-priority job. A
 * yielded low-priority job yields to high or medium. A job suspended in
 * waitFor is not on this stack, so it does not block those dequeues.
 * A ready wait is adopted before a newly queued job of the same priority.
 * This call then resumes the top scheduled task once. A yield is posted as
 * another executor turn. A wait is parked instead, and another turn is
 * posted only when some other job is runnable.
 */
template <template <class> class QueueType>
void Dmn_Runtime_Manager<QueueType>::execRuntimeJobInternal() {
  Dmn_Runtime_Job::Priority state{}; // kSched when the scheduler stack is empty

  assert(isRunInAsyncThread());
  assert(this->m_sched_job.size() == this->m_sched_task.size());

  if (!this->m_sched_job.empty()) {
    state = this->m_sched_job.top().m_priority;
  }

  try {
    if (state != Dmn_Runtime_Job::Priority::kHigh) {
      if (!this->adoptReadyWait(Dmn_Runtime_Job::Priority::kHigh)) {
        auto item{m_highQueue.popNoWait()};

        if (item) {
          this->addRuntimeJobToCoroutineSchedulerContext(std::move(*item));
        } else if (state != Dmn_Runtime_Job::Priority::kMedium) {
          if (!this->adoptReadyWait(Dmn_Runtime_Job::Priority::kMedium)) {
            item = m_mediumQueue.popNoWait();

            if (item) {
              this->addRuntimeJobToCoroutineSchedulerContext(std::move(*item));
            } else if (state != Dmn_Runtime_Job::Priority::kLow) {
              if (!this->adoptReadyWait(Dmn_Runtime_Job::Priority::kLow)) {
                item = m_lowQueue.popNoWait();
                if (item) {
                  this->addRuntimeJobToCoroutineSchedulerContext(
                      std::move(*item));
                }
              }
            }
          }
        }
      }
    }

    assert(this->m_sched_job.size() == this->m_sched_task.size());

    auto jobsCountInScheduler{this->m_sched_job.size()};

    if (jobsCountInScheduler > 0) {
      bool done{this->runRuntimeCoroutineScheduler()};

      if (!done && this->isTopWaiting()) {
        this->parkWaitingJob();

        if (this->hasRunnableWorkBesidesWaits()) {
          this->runRuntimeJobExecutor();
        }
      } else if (!done) {
        assert(!this->m_sched_job.empty());
        assert(!this->m_sched_task.empty());
        assert(this->m_sched_job.size() == jobsCountInScheduler);

        this->runRuntimeJobExecutor();
      } else if (this->m_sched_job.size() < jobsCountInScheduler &&
                 this->m_jobs_count.fetch_sub(1) > 1) {
        this->runRuntimeJobExecutor();
      } else {
        assert(this->m_sched_job.empty());
        assert(this->m_sched_task.empty());
        assert(0 == m_jobs_count.load(std::memory_order_acquire));
      }
    }
  } catch (...) {
    if (this->m_jobs_count.fetch_sub(1) > 1) {
      this->runRuntimeJobExecutor();
    }
  }
}

/**
 * @brief Unblock enterMainLoop() after joining the signal-wait thread.
 *
 * The first caller performs the wake, join, and timer disarm. A concurrent
 * or later caller does not disarm the timer while that join is still in
 * progress.
 */
template <template <class> class QueueType>
void Dmn_Runtime_Manager<QueueType>::exitMainLoop() {
  if (!m_main_exit_flag.test_and_set(std::memory_order_release)) {
    m_main_enter_flag.clear(std::memory_order_release);

    // Wake the sigwait thread directly. A process-wide SIGALRM can be stolen
    // by another thread or disarmed by a concurrent exitMainLoop before
    // sigwait observes it, and this join has no other deadline. Force the
    // wake signal out of SIG_IGN so macOS does not discard it at generation.
    if (m_signalWaitProc && m_signalWaitProc->isJoinable()) {
      struct sigaction wakeAction {};
      wakeAction.sa_handler = SIG_DFL;
      sigemptyset(&wakeAction.sa_mask);
      (void)sigaction(kSignalWaitWakeSignal, &wakeAction, nullptr);
      (void)m_signalWaitProc->sendSignal(kSignalWaitWakeSignal);
      m_signalWaitProc->wait();
      m_signalWaitProc = {};
    }

    // Disarm only after the waiter has exited. Doing this from a second
    // caller used to cancel the only wakeup while the first caller was still
    // blocked in the join.
    if (m_pimpl) {
      this->setNextTimer(0, 0);
    }
  }

  m_main_exit_flag.notify_all();
}

/**
 * @brief Start the signal-wait thread and block the caller until
 *        exitMainLoop().
 *
 * Pending jobs are started on the asynchronous thread before the wait.
 * This function does not itself execute job or hook callbacks.
 */
template <template <class> class QueueType>
void Dmn_Runtime_Manager<QueueType>::enterMainLoop() {
  // If there are already pending jobs (e.g., from a prior run), ensure the
  // runtime job executor is started so the system does not remain idle.
  bool startJobExecutor{m_jobs_count.load(std::memory_order_acquire) > 0};

  if (m_main_enter_flag.test_and_set(std::memory_order_acquire)) {
    assert(false && "Error: enter main loop twice without exit");

    throw std::runtime_error("Error: enter main loop twice without exit");
  }

  m_main_exit_flag.clear(std::memory_order_release);
  m_main_enter_flag.notify_all();
  Dmn_Proc::yield();

  m_signalWaitProc = std::make_unique<Dmn_Proc>(
      "DmnRuntimeManager_SignalWait", [this]() -> void {
        // Consume a pending shutdown wake so it cannot stay queued after the
        // waiter exits and later take the default terminate action.
        auto drainWakeSignal{[]() {
          sigset_t pending{};
          if (sigpending(&pending) != 0 ||
              !sigismember(&pending, kSignalWaitWakeSignal)) {
            return;
          }

          sigset_t wake{};
          sigemptyset(&wake);
          sigaddset(&wake, kSignalWaitWakeSignal);
          int drained{};
          (void)sigwait(&wake, &drained);
        }};

        while (true) {
          if (m_main_exit_flag.test(std::memory_order_acquire)) {
            drainWakeSignal();
            break;
          }

#if defined(__APPLE__)
          // macOS has no sigtimedwait. The directed SIGUSR1 is the wake;
          // every runtime thread blocks it, and exitMainLoop keeps it out of
          // SIG_IGN, so another thread cannot discard it.
          int signo{};
          const int err{sigwait(&m_mask, &signo)};
          if (err != 0) {
            throw std::runtime_error("Error in sigwait: " +
                                     std::system_category().message(err));
          }
#else
          // Bound the wait so a lost wake cannot park shutdown forever.
          constexpr long kWaitSliceNsec{100000000};
          timespec timeout{};
          timeout.tv_nsec = kWaitSliceNsec;
          siginfo_t info{};
          const int signo{sigtimedwait(&m_mask, &info, &timeout)};
          if (signo < 0) {
            if (errno == EAGAIN || errno == EINTR) {
              continue;
            }

            throw std::runtime_error("Error in sigtimedwait: " +
                                     std::system_category().message(errno));
          }
#endif

          if (m_main_exit_flag.test(std::memory_order_acquire)) {
            break;
          }
          if (signo == kSignalWaitWakeSignal) {
            continue;
          }

          this->addExecTask(
              [this, signo]() { this->execSignalHandlerHookInternal(signo); });
        }
      });

  if (!m_signalWaitProc->exec()) {
    throw std::runtime_error(
        "Failed to start DmnRuntimeManager_SignalWait task");
  }

  if (startJobExecutor) {
    this->runRuntimeJobExecutor();
  }

  while (!m_main_exit_flag.test(std::memory_order_acquire)) {
    m_main_exit_flag.wait(false, std::memory_order_acquire);
  }
}

/**
 * @brief Invoke client hooks for @p signo, then the internal hook.
 *
 * Client hooks run in registration order. Must be called from the
 * asynchronous thread. Exceptions from a hook are not caught here.
 *
 * @param signo POSIX signal number received by the signal-wait thread.
 */
template <template <class> class QueueType>
void Dmn_Runtime_Manager<QueueType>::execSignalHandlerHookInternal(int signo) {
  assert(isRunInAsyncThread());

  auto ext_hooks{m_signal_handler_hooks_external.find(signo)};
  if (m_signal_handler_hooks_external.end() != ext_hooks) {
    for (auto &fnc : ext_hooks->second) {
      fnc(signo);
    }
  }

  auto hook{m_signal_handler_hooks.find(signo)};
  if (m_signal_handler_hooks.end() != hook) {
    hook->second(signo);
  }
}

/**
 * @brief Return @c true if the caller is running inside the runtime's
 * singleton asynchronous thread context.
 *
 * @return @c true after the asynchronous thread has published its id and
 * the caller is that thread. @c false before publication and for every
 * other thread.
 */
template <template <class> class QueueType>
auto Dmn_Runtime_Manager<QueueType>::isRunInAsyncThread() -> bool {
  return std::this_thread::get_id() == m_asyncThreadId;
}

template <template <class> class QueueType>
void Dmn_Runtime_Manager<QueueType>::registerSignalHandlerHook(
    int signo, SignalHandlerHook &&hook) {
  this->addExecTask([this, signo, hook = std::move(hook)]() mutable {
    this->registerSignalHandlerHookInternal(signo, std::move(hook));
  });
}

/**
 * @brief Register an external signal handler hook for @p signo (internal
 * helper called within the async thread context).
 *
 * Client hooks run before the internal hook for the same signal. Storing a
 * hook does not change the wait set. @c SIGKILL and @c SIGSTOP cannot be
 * caught, and a hook for any signal outside the fixed wait set is never
 * invoked by the runtime.
 *
 * Must be called from within the singleton asynchronous thread context.
 *
 * @param signo The POSIX signal number.
 * @param hook  The handler hook to invoke when @p signo is raised.
 */
template <template <class> class QueueType>
void Dmn_Runtime_Manager<QueueType>::registerSignalHandlerHookInternal(
    int signo, SignalHandlerHook &&hook) {
  assert(isRunInAsyncThread());

  auto &extHandlerHooks = m_signal_handler_hooks_external[signo];
  extHandlerHooks.push_back(std::move(hook));
}

template <template <class> class QueueType>
void Dmn_Runtime_Manager<QueueType>::runPriorToCreateInstance() {
  // Replace the static wait set, then block it on this thread. Descendants
  // inherit the resulting mask. Signals already blocked here stay blocked
  // but are not added to the wait set.
  sigset_t old_mask{};
  int err{};

  sigemptyset(&Dmn_Runtime_Manager::s_processSignalMask);
  sigaddset(&Dmn_Runtime_Manager::s_processSignalMask, SIGALRM);
  sigaddset(&Dmn_Runtime_Manager::s_processSignalMask, SIGINT);
  sigaddset(&Dmn_Runtime_Manager::s_processSignalMask, SIGTERM);
  sigaddset(&Dmn_Runtime_Manager::s_processSignalMask, SIGQUIT);
  sigaddset(&Dmn_Runtime_Manager::s_processSignalMask, SIGHUP);
  sigaddset(&Dmn_Runtime_Manager::s_processSignalMask, kSignalWaitWakeSignal);

  struct sigaction wakeAction {};
  wakeAction.sa_handler = SIG_DFL;
  sigemptyset(&wakeAction.sa_mask);
  if (sigaction(kSignalWaitWakeSignal, &wakeAction, nullptr) != 0) {
    throw std::runtime_error("Error in sigaction: " +
                             std::string{strerror(errno)});
  }

  err = pthread_sigmask(SIG_BLOCK, &Dmn_Runtime_Manager::s_processSignalMask,
                        &old_mask);
  if (0 != err) {
    throw std::runtime_error("Error in pthread_sigmask: " +
                             std::string{strerror(err)});
  }
}

/**
 * @brief Coroutine task scheduler entry point.
 *
 * Resumes the top scheduled task once. One resume either finishes the task
 * or suspends it. Returns true when the task has finished and been removed,
 * and false when it remains scheduled for a later executor turn.
 *
 * @return True when the top task completed and was removed. False when it
 * suspended and remains scheduled for a later executor turn.
 */
template <template <class> class QueueType>
auto Dmn_Runtime_Manager<QueueType>::runRuntimeCoroutineScheduler() -> bool {
  bool complete{true};

  assert(isRunInAsyncThread());
  assert(this->m_sched_task.size() > 0);
  assert(this->m_sched_job.size() > 0);
  assert(this->m_sched_task.size() == this->m_sched_job.size());

  const Dmn_Runtime_Job &runningJob = this->m_sched_job.top();

  auto &task = this->m_sched_task.top();

  try {
    if (task.isValid()) {
      // One resume either finishes the task or suspends it. A suspension is
      // resumed on a later executor turn, not in this call.
      do {
        task.m_handle.resume();

        if (task.m_handle.done()) {
          auto &ep = task.m_handle.promise().m_except;
          if (ep && runningJob.m_onErrorFnc) {
            std::rethrow_exception(ep);
          }

          break;
        } else {
          assert(!this->m_sched_job.empty());
          assert(!this->m_sched_task.empty());
          complete = false;

          break;
        }
      } while (true);
    }
  } catch (...) {
    try {
      if (runningJob.m_onErrorFnc) {
        std::exception_ptr ep{std::current_exception()};

        runningJob.m_onErrorFnc(ep);
      }
    } catch (...) {
      // A throw from the error callback is ignored so this turn can finish.
    }
  }

  if (complete) {
    this->m_sched_task.pop();
    this->m_sched_job.pop();
  }

  return complete;
}

template <template <class> class QueueType>
void Dmn_Runtime_Manager<QueueType>::armWait(std::function<void()> work) {
  assert(isRunInAsyncThread());
  assert(!m_pendingWait.has_value());

  m_pendingWait = std::move(work);
}

template <template <class> class QueueType>
void Dmn_Runtime_Manager<QueueType>::parkWaitingJob() {
  assert(isRunInAsyncThread());
  assert(m_pendingWait.has_value());
  assert(!m_sched_task.empty());
  assert(!m_sched_job.empty());

  auto work{std::move(*m_pendingWait)};
  m_pendingWait.reset();

  auto task{std::move(m_sched_task.top())};
  auto job{std::move(m_sched_job.top())};
  m_sched_task.pop();
  m_sched_job.pop();

  if (task.isValid()) {
    task.m_handle.promise().m_suspendKind =
        Dmn_Runtime_Task::promise_type::SuspendKind::kNone;
  }

  if (m_waitClosed.load(std::memory_order_acquire)) {
    this->m_jobs_count.fetch_sub(1, std::memory_order_acq_rel);

    return;
  }

  const auto id{++m_nextWaitId};

  {
    std::lock_guard lock{m_waitMutex};

    auto [it, inserted]{m_parkedWaits.try_emplace(id)};
    assert(inserted);
    it->second.job = std::move(job);
    it->second.task = std::move(task);
    ++m_waitingCount;

    // work is already a copyable wrapper. Dmn_Proc stores std::function.
    it->second.worker = std::make_unique<Dmn_Proc>(
        "DmnRuntimeWait",
        [this, id, work = std::move(work)]() {
          work();
          this->completeWait(id);
        },
        Dmn_Proc::ExceptionPolicy::kCaptureAndRethrowFromWait);

    if (!it->second.worker->exec()) {
      m_parkedWaits.erase(it);
      --m_waitingCount;

      throw std::runtime_error("waitFor worker failed to start");
    }
  }
}

template <template <class> class QueueType>
void Dmn_Runtime_Manager<QueueType>::completeWait(std::uint64_t id) {
  if (m_waitClosed.load(std::memory_order_acquire)) {
    return;
  }

  this->addExecTask([this, id]() {
    if (m_waitClosed.load(std::memory_order_acquire)) {
      return;
    }

    std::unique_ptr<Dmn_Proc> worker{};

    {
      std::lock_guard lock{m_waitMutex};

      auto it{m_parkedWaits.find(id)};
      if (it == m_parkedWaits.end()) {
        return;
      }

      worker = std::move(it->second.worker);
      const auto index{static_cast<std::size_t>(it->second.job.m_priority)};
      m_readyWaits.at(index).push_back(id);
      if (m_waitingCount > 0) {
        --m_waitingCount;
      }
    }

    // The callable has already returned. This join is thread teardown, not
    // the blocking call. Destroying a still-joinable Dmn_Proc would cancel.
    if (worker && worker->isJoinable()) {
      try {
        static_cast<void>(worker->wait());
      } catch (...) {
        // The callable's exception is already stored for await_resume.
      }
    }

    if (!m_waitClosed.load(std::memory_order_acquire)) {
      this->runRuntimeJobExecutor();
    }
  });
}

template <template <class> class QueueType>
auto Dmn_Runtime_Manager<QueueType>::adoptReadyWait(
    Dmn_Runtime_Job::Priority priority) -> bool {
  assert(isRunInAsyncThread());

  std::lock_guard lock{m_waitMutex};
  auto &ready{m_readyWaits.at(static_cast<std::size_t>(priority))};
  if (ready.empty()) {
    return false;
  }

  const auto id{ready.front()};
  ready.pop_front();
  auto node{m_parkedWaits.extract(id)};
  if (!node) {
    return false;
  }

  m_sched_task.push(std::move(node.mapped().task));
  m_sched_job.push(std::move(node.mapped().job));

  return true;
}

template <template <class> class QueueType>
auto Dmn_Runtime_Manager<QueueType>::hasRunnableWorkBesidesWaits() -> bool {
  if (!m_sched_job.empty()) {
    return true;
  }

  std::lock_guard lock{m_waitMutex};
  for (const auto &ready : m_readyWaits) {
    if (!ready.empty()) {
      return true;
    }
  }

  return m_jobs_count.load(std::memory_order_acquire) > m_waitingCount;
}

template <template <class> class QueueType>
auto Dmn_Runtime_Manager<QueueType>::isTopWaiting() -> bool {
  if (m_sched_task.empty() || !m_sched_task.top().isValid()) {
    return false;
  }

  return m_sched_task.top().m_handle.promise().m_suspendKind ==
         Dmn_Runtime_Task::promise_type::SuspendKind::kWait;
}

template <template <class> class QueueType>
void Dmn_Runtime_Manager<QueueType>::abandonParkedWaits() {
  std::vector<std::unique_ptr<Dmn_Proc>> workers{};

  {
    std::lock_guard lock{m_waitMutex};
    m_waitClosed.store(true, std::memory_order_release);

    for (auto &entry : m_parkedWaits) {
      if (entry.second.worker) {
        workers.push_back(std::move(entry.second.worker));
      }
    }
  }

  for (auto &worker : workers) {
    if (worker && worker->isJoinable()) {
      try {
        static_cast<void>(worker->wait());
      } catch (...) {
        // Shutdown drops the parked coroutine. The worker must still be joined.
      }
    }
  }

  std::lock_guard lock{m_waitMutex};
  m_parkedWaits.clear();

  for (auto &ready : m_readyWaits) {
    ready.clear();
  }

  m_waitingCount = 0;
  m_pendingWait.reset();
}

/**
 * @brief Post one execRuntimeJobInternal() turn to the asynchronous thread.
 *
 * This does not run the job on the caller.
 */
template <template <class> class QueueType>
void Dmn_Runtime_Manager<QueueType>::runRuntimeJobExecutor() {
  this->addExecTask([this]() -> void { this->execRuntimeJobInternal(); });
}

/**
 * @brief Arm @c SIGALRM to fire at the given absolute @c TimePoint.
 *
 * If @p tp is not in the future, the alarm is scheduled 10 microseconds
 * ahead. A null implementation pointer is ignored by the platform function.
 *
 * @param tp The absolute monotonic time point at which @c SIGALRM should fire.
 */
template <template <class> class QueueType>
void Dmn_Runtime_Manager<QueueType>::setNextTimerAt(TimePoint tp) {
  detail::Dmn_Runtime_Manager_Impl_setNextTimerAt(this->m_pimpl, tp);
}

/**
 * @brief Arm SIGALRM after @p sec seconds and @p nsec nanoseconds.
 *
 * A zero value disarms the timer. Where POSIX timers are unavailable, the
 * platform function truncates @p nsec to microseconds.
 *
 * @param sec Whole seconds from now before SIGALRM fires.
 * @param nsec Additional nanoseconds, added to @p sec.
 */
template <template <class> class QueueType>
void Dmn_Runtime_Manager<QueueType>::setNextTimer(SecInt sec, NSecInt nsec) {
  detail::Dmn_Runtime_Manager_Impl_setNextTimer(m_pimpl, sec, nsec);
}

} // namespace dmn

#endif // DMN_RUNTIME_HPP_
