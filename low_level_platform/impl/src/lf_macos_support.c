/**
 * @file
 * @author Edward A. Lee
 * @author Soroush Bateni
 *
 * @brief MacOS API support for the C target of Lingua Franca.
 */

#ifdef PLATFORM_Darwin
/* MacOS API support for the C target of Lingua Franca. */

#include "platform/lf_macos_support.h"
#include "low_level_platform.h"
#include "tag.h"

#if defined LF_SINGLE_THREADED
#include "lf_os_single_threaded_support.c"
#else
#include "lf_POSIX_threads_support.c"

/**
 * Real-time scheduling API not implemented for macOS.
 */
int lf_thread_set_cpu(lf_thread_t thread, size_t cpu_number) { return -1; }

int lf_thread_set_priority(lf_thread_t thread, int priority) { return -1; }

int lf_thread_set_scheduling_policy(lf_thread_t thread, lf_scheduling_policy_t* policy) { return -1; }
#endif

#include "platform/lf_unix_clock_support.h"

#if defined(__APPLE__)
#include "logging.h"
#include "logging_macros.h"

#include <stdbool.h>
#include <pthread.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>

// Real-time policy parameters for threads that perform timed waits.
// The computation is the CPU time the thread may use before it can be preempted,
// and the constraint is the latency within which that computation should complete.
#define LF_MACOS_RT_COMPUTATION_NS MSEC(5)
#define LF_MACOS_RT_CONSTRAINT_NS MSEC(10)

static uint32_t ns_to_mach_absolute_time(interval_t ns, const mach_timebase_info_data_t* timebase) {
  return (uint32_t)((ns * timebase->denom) / timebase->numer);
}

void lf_disable_timer_coalescing(void) {
  static _Thread_local bool attempted = false;
  if (attempted) {
    return;
  }
  attempted = true;

  mach_timebase_info_data_t timebase;
  if (mach_timebase_info(&timebase) != KERN_SUCCESS || timebase.numer == 0) {
    lf_print_warning("Could not get the Mach timebase. Timer coalescing remains enabled.");
    return;
  }
  // macOS coalesces timers for ordinary threads (allowing wakeups up to 1/8 of the wait
  // duration late, capped at 1 ms), but not for threads with the real-time policy.
  thread_time_constraint_policy_data_t policy = {
      .period = 0,
      .computation = ns_to_mach_absolute_time(LF_MACOS_RT_COMPUTATION_NS, &timebase),
      .constraint = ns_to_mach_absolute_time(LF_MACOS_RT_CONSTRAINT_NS, &timebase),
      .preemptible = TRUE,
  };
  kern_return_t result = thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY,
                                           (thread_policy_t)&policy, THREAD_TIME_CONSTRAINT_POLICY_COUNT);
  if (result != KERN_SUCCESS) {
    lf_print_warning("Failed to set real-time thread policy (error %d). Timer coalescing remains enabled.", result);
  } else {
    LF_PRINT_DEBUG("Disabled timer coalescing for the calling thread.");
  }
}
#else
// The "Mac" platform can be compiled on a non-Apple host, where Mach APIs are unavailable.
void lf_disable_timer_coalescing(void) {}
#endif // defined(__APPLE__)

// See `man 2 clock_nanosleep` for return values
int lf_sleep(interval_t sleep_duration) {
  const struct timespec tp = convert_ns_to_timespec(sleep_duration);
  struct timespec remaining;
  return nanosleep((const struct timespec*)&tp, (struct timespec*)&remaining);
}

int _lf_interruptable_sleep_until_locked(environment_t* env, instant_t wakeup_time) {
  (void)env;
  interval_t sleep_duration = wakeup_time - lf_time_physical();

  if (sleep_duration <= 0) {
    return 0;
  } else {
    return lf_sleep(sleep_duration);
  }
}

int lf_nanosleep(interval_t sleep_duration) { return lf_sleep(sleep_duration); }
#endif
