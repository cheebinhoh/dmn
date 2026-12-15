/**
 * Copyright © 2025 - 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-runtime.cpp
 * @brief Platform timer used by Dmn_Runtime_Manager to deliver SIGALRM.
 */

#include "dmn-runtime.hpp"

#include <cassert>
#include <cerrno>
#include <chrono>
#include <ctime>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <sys/time.h>
#include <system_error>

namespace dmn {

namespace detail {

// Platform-specific timer state. POSIX timers are used when available;
// otherwise the process-wide ITIMER_REAL interval timer is used.
struct Dmn_Runtime_Manager_Impl {
#ifdef _POSIX_TIMERS
  timer_t m_timerid{};
  bool m_timer_created{};
#else
  bool m_timer_created{};
#endif
};

/**
 * @brief Allocate the platform timer and leave it disarmed.
 *
 * Uses timer_create(CLOCK_MONOTONIC) with SIGEV_SIGNAL and SIGALRM when
 * _POSIX_TIMERS is available. Otherwise marks the setitimer backend ready.
 * A zero it_value disarms either backend. Ownership transfers to the caller,
 * which must call Dmn_Runtime_Manager_Impl_destroy().
 *
 * @return Owning pointer to the new implementation.
 *
 * @throws std::runtime_error if timer_create() fails or the initial disarm
 * fails. A failed disarm also destroys the partial object before the throw.
 */
auto Dmn_Runtime_Manager_Impl_create() -> Dmn_Runtime_Manager_Impl * {
  auto *impl = new Dmn_Runtime_Manager_Impl;

#ifdef _POSIX_TIMERS
  struct sigevent sev {};

  // SIGEV_SIGNAL is process-directed. Another thread that has not blocked
  // SIGALRM can take the expiry before the waiter.
  sev.sigev_notify = SIGEV_SIGNAL;
  sev.sigev_signo = SIGALRM;
  int err{timer_create(CLOCK_MONOTONIC, &sev, &(impl->m_timerid))};
  if (-1 == err) {
    delete impl;

    throw std::runtime_error("Error in timer_create: " +
                             std::system_category().message(errno));
  }

  impl->m_timer_created = true;
#else /* _POSIX_TIMERS */
  impl->m_timer_created = true;
#endif

  try {
    Dmn_Runtime_Manager_Impl_setNextTimer(impl, 0, 0);
  } catch (...) {
    Dmn_Runtime_Manager_Impl_destroy(&impl);

    throw;
  }

  return impl;
}

/**
 * @brief Disarm the timer, delete it when one exists, and free the object.
 *
 * @param impl_ptr Address of the implementation pointer. Set to null before
 * return. A throw from the disarm is ignored so the object is still freed.
 */
void Dmn_Runtime_Manager_Impl_destroy(
    Dmn_Runtime_Manager_Impl **impl_ptr) noexcept {
  assert(impl_ptr);
  assert(*impl_ptr);

  try {
    Dmn_Runtime_Manager_Impl_setNextTimer(*impl_ptr, 0, 0);
  } catch (...) {
    // Destruction must finish even if the platform timer rejects the disarm.
  }

#ifdef _POSIX_TIMERS
  if ((*impl_ptr)->m_timer_created) {
    // timer_delete errors cannot be reported from this noexcept function.
    (void)timer_delete((*impl_ptr)->m_timerid);
  }
#endif

  (*impl_ptr)->m_timer_created = false;

  delete *impl_ptr;
  (*impl_ptr) = nullptr;
}

/**
 * @brief Arm SIGALRM at an absolute @c steady_clock time point.
 *
 * A null @p impl is ignored. A due time that is not in the future is armed
 * 10 microseconds ahead. Zero would disarm the timer, so a past due time
 * must not be passed through as a zero interval.
 *
 * @param impl Platform timer state. May be null.
 * @param tp Absolute monotonic time at which SIGALRM should fire.
 */
void Dmn_Runtime_Manager_Impl_setNextTimerAt(Dmn_Runtime_Manager_Impl *impl,
                                             TimePoint tp) {
  if (!impl) {
    return;
  }

  TimePoint tpNow{std::chrono::steady_clock::now()};

  auto diff{tp - tpNow};

  if (diff <= std::chrono::nanoseconds::zero()) {
    // 10 microseconds, not zero: a zero it_value disarms the timer.
    Dmn_Runtime_Manager_Impl_setNextTimer(impl, 0, 10000);
  } else {
    auto secs{std::chrono::duration_cast<std::chrono::seconds>(diff)};
    auto nsecs{
        std::chrono::duration_cast<std::chrono::nanoseconds>(diff - secs)};

    Dmn_Runtime_Manager_Impl_setNextTimer(impl, secs.count(), nsecs.count());
  }
}

/**
 * @brief Arm SIGALRM after @p sec seconds and @p nsec nanoseconds.
 *
 * A zero value disarms the timer. The interval is one-shot. On the
 * setitimer fallback, @p nsec is truncated to microseconds.
 *
 * @param impl Platform timer state. Must not be null, and its timer must
 * already have been created.
 * @param sec Whole seconds until SIGALRM fires.
 * @param nsec Additional nanoseconds until SIGALRM fires.
 */
void Dmn_Runtime_Manager_Impl_setNextTimer(Dmn_Runtime_Manager_Impl *impl,
                                           SecInt sec, NSecInt nsec) {
  assert(impl);
  assert(impl->m_timer_created);

#ifdef _POSIX_TIMERS
  struct itimerspec its {};

  its.it_value.tv_sec = sec;
  its.it_value.tv_nsec = nsec;
  its.it_interval.tv_sec = 0;
  its.it_interval.tv_nsec = 0;

  int err{timer_settime(impl->m_timerid, 0, &its, nullptr)};
  if (-1 == err) {
    throw std::runtime_error("Error in timer_settime: " +
                             std::system_category().message(errno));
  }
#else /* _POSIX_TIMERS */
  struct itimerval timer {};

  timer.it_value.tv_sec = sec;
  // setitimer resolution is microseconds, so sub-microsecond values truncate.
  timer.it_value.tv_usec = nsec / 1000;

  timer.it_interval.tv_sec = 0;
  timer.it_interval.tv_usec = 0;

  int err{setitimer(ITIMER_REAL, &timer, nullptr)};
  if (-1 == err) {
    throw std::runtime_error("Error in setitimer: " +
                             std::system_category().message(errno));
  }
#endif
}

} // namespace detail

} // namespace dmn
