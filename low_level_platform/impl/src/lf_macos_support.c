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
#include "logging.h"
#include "tag.h"

/*
 * The Mac target is also compiled on Linux by test/C/src/target/Platform.lf,
 * which defines PLATFORM_Darwin without a Mac SDK. Mach headers and the
 * realtime scheduling policy exist only when building with an Apple toolchain.
 */
#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <stdbool.h>
#include <stdint.h>

/**
 * Convert nanoseconds to mach absolute time units.
 * Returns 0 if the conversion does not fit in the uint32_t the policy struct uses.
 */
static uint32_t ns_to_mach_absolute(interval_t ns) {
  mach_timebase_info_data_t timebase;
  if (mach_timebase_info(&timebase) != KERN_SUCCESS || timebase.numer == 0) {
    return 0;
  }
  uint64_t ticks = ((uint64_t)ns * (uint64_t)timebase.denom) / (uint64_t)timebase.numer;
  if (ticks == 0 || ticks > UINT32_MAX) {
    return 0;
  }
  return (uint32_t)ticks;
}

/**
 * Put mach_thread in the realtime band so its sleeps are not postponed by timer
 * coalescing. time_slice_ns is the computation budget; 0 selects 2 ms.
 * The period is 0 because the runtime thread has no fixed arrival interval.
 */
static int set_time_constraint_policy(thread_port_t mach_thread, interval_t time_slice_ns) {
  if (mach_thread == MACH_PORT_NULL) {
    return -1;
  }

  // The kernel rejects a computation outside 50 us .. 50 ms.
  interval_t computation_ns = time_slice_ns == 0 ? MSEC(2) : time_slice_ns;
  if (computation_ns < USEC(50) || computation_ns > MSEC(50)) {
    return -1;
  }

  // constraint must be >= computation. Twice the computation is the smallest
  // constraint that does not make the kernel raise the computation
  // (it does so when computation < constraint/2).
  uint32_t computation = ns_to_mach_absolute(computation_ns);
  uint32_t constraint = ns_to_mach_absolute(computation_ns * 2);
  if (computation == 0 || constraint == 0) {
    return -1;
  }

  thread_time_constraint_policy_data_t realtime = {
      .period = 0,
      .computation = computation,
      .constraint = constraint,
      .preemptible = TRUE,
  };
  return thread_policy_set(mach_thread, THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&realtime,
                           THREAD_TIME_CONSTRAINT_POLICY_COUNT);
}
#endif // defined(__APPLE__)

#if defined(__APPLE__)
/**
 * True when this thread is already in the realtime band, so a precise wait
 * must not change its policy and must not restore fair scheduling afterward.
 */
static bool thread_is_realtime(thread_port_t thread) {
  if (thread == MACH_PORT_NULL) {
    return false;
  }
  thread_time_constraint_policy_data_t info;
  mach_msg_type_number_t count = THREAD_TIME_CONSTRAINT_POLICY_COUNT;
  boolean_t get_default = FALSE;
  kern_return_t result =
      thread_policy_get(thread, THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&info, &count, &get_default);
  // get_default is TRUE when the thread is not realtime. The kernel then
  // returns the default template instead of this thread's policy.
  return result == KERN_SUCCESS && !get_default;
}

static void restore_fair_policy(thread_port_t thread) {
  if (thread == MACH_PORT_NULL) {
    return;
  }
  thread_extended_policy_data_t fair = {.timeshare = TRUE};
  thread_policy_set(thread, THREAD_EXTENDED_POLICY, (thread_policy_t)&fair, THREAD_EXTENDED_POLICY_COUNT);
}

// Depth is per thread because each thread's Mach policy is its own.
// promoted is 1 only when the outermost begin changed this thread's policy.
static _Thread_local int precise_wait_depth = 0;
static _Thread_local int precise_wait_promoted = 0;

void lf_begin_precise_wait(void) {
  if (precise_wait_depth++ > 0) {
    return;
  }
  thread_port_t self = mach_thread_self();
  if (!thread_is_realtime(self) && set_time_constraint_policy(self, 0) == 0) {
    precise_wait_promoted = 1;
  }
  if (self != MACH_PORT_NULL) {
    mach_port_deallocate(mach_task_self(), self);
  }
}

void lf_end_precise_wait(void) {
  if (precise_wait_depth == 0 || --precise_wait_depth > 0) {
    return;
  }
  if (!precise_wait_promoted) {
    return;
  }
  precise_wait_promoted = 0;
  thread_port_t self = mach_thread_self();
  restore_fair_policy(self);
  if (self != MACH_PORT_NULL) {
    mach_port_deallocate(mach_task_self(), self);
  }
}
#else
void lf_begin_precise_wait(void) {}
void lf_end_precise_wait(void) {}
#endif // defined(__APPLE__)

#if defined LF_SINGLE_THREADED
#include "lf_os_single_threaded_support.c"
#else
#include "lf_POSIX_threads_support.c"

/**
 * CPU affinity and POSIX priority are not available on macOS.
 * Realtime scheduling is lf_thread_set_scheduling_policy().
 */
int lf_thread_set_cpu(lf_thread_t thread, size_t cpu_number) {
  (void)thread;
  (void)cpu_number;
  return -1;
}

int lf_thread_set_priority(lf_thread_t thread, int priority) {
  (void)thread;
  (void)priority;
  return -1;
}

int lf_thread_set_scheduling_policy(lf_thread_t thread, lf_scheduling_policy_t* policy) {
#if defined(__APPLE__)
  if (policy == NULL) {
    return -1;
  }

  thread_port_t mach_thread = pthread_mach_thread_np((pthread_t)thread);

  if (policy->policy == LF_SCHED_FAIR) {
    if (mach_thread == MACH_PORT_NULL) {
      return -1;
    }
    thread_extended_policy_data_t fair = {.timeshare = TRUE};
    return thread_policy_set(mach_thread, THREAD_EXTENDED_POLICY, (thread_policy_t)&fair, THREAD_EXTENDED_POLICY_COUNT);
  }

  if (policy->policy != LF_SCHED_PRIORITY && policy->policy != LF_SCHED_TIMESLICE) {
    return -1;
  }
  if (policy->priority > LF_SCHED_MAX_PRIORITY || policy->priority < LF_SCHED_MIN_PRIORITY) {
    return -1;
  }

  return set_time_constraint_policy(mach_thread, policy->time_slice);
#else
  // Cross-compiling the Mac target without a Mac SDK, as in Platform.lf on Linux.
  (void)thread;
  (void)policy;
  return -1;
#endif // defined(__APPLE__)
}
#endif

#include "platform/lf_unix_clock_support.h"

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
