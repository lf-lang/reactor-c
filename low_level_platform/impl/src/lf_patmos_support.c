/**
 * @file
 * @brief Patmos support for the C target of Lingua Franca.
 *
 * @author Ehsan Khodadad
 * @author Luca Pezzarossa
 * @author Martin Schoeberl
 */
#if defined(PLATFORM_PATMOS)
#include <time.h>
#include <errno.h>
#include <assert.h>
#include "platform/lf_patmos_support.h"
#include "low_level_platform.h"
#include <machine/rtc.h>
#include <machine/exceptions.h>
#if !defined(LF_SINGLE_THREADED)
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#endif

int lf_disable_interrupts_nested(void);
int lf_enable_interrupts_nested(void);

// Keep track of physical actions being entered into the system
static volatile bool _lf_async_event = false;

/**
 * @brief Sleep until an absolute time.
 * Since there is no sleep mode in Patmos, and energy saving is not important for real-time systems,
 * we just used a busy sleep.
 *
 * @param wakeup int64_t time of wakeup
 * @return int 0 if successful sleep, -1 if awoken by async event
 */

int _lf_interruptable_sleep_until_locked(environment_t* env, instant_t wakeup) {
  (void)env;
  instant_t now;
  _lf_async_event = false;
  lf_enable_interrupts_nested();

  _lf_clock_gettime(&now);
  // Match other platforms: skip the spin if wakeup is already in the past.
  while ((now < wakeup) && !_lf_async_event) {
    _lf_clock_gettime(&now);
  }

  lf_disable_interrupts_nested();

  if (_lf_async_event) {
    _lf_async_event = false;
    return -1;
  }
  return 0;
}

int lf_sleep(interval_t sleep_duration) {
  if (sleep_duration <= 0LL) {
    return 0;
  }

  instant_t now;
  _lf_clock_gettime(&now);
  instant_t wakeup = now + sleep_duration;

  // Do busy sleep
  while (now < wakeup) {
    _lf_clock_gettime(&now);
  }
  return 0;
}

/**
 * Pause execution for a number of nanoseconds.
 *
 * @return 0 for success, or -1 for failure. In case of failure, errno will be
 *  set appropriately (see `man 2 clock_nanosleep`).
 */
int lf_nanosleep(interval_t requested_time) { return lf_sleep(requested_time); }

/**
 * Patmos clock does not need initialization.
 */
void _lf_initialize_clock() {
#if !defined(LF_SINGLE_THREADED)
  initialize_lf_patmos_core_configuration();
#endif
}

/**
 * Write the current time in nanoseconds into the location given by the argument.
 * This returns 0 (it never fails, assuming the argument gives a valid memory location).
 */

int _lf_clock_gettime(instant_t* t) {

  assert(t != NULL);

  // Widen before multiplying so a 32-bit usec counter cannot overflow in int arithmetic.
  *t = (instant_t)get_cpu_usecs() * 1000LL;

  return 0;
}

#if defined(LF_SINGLE_THREADED)

static volatile int _lf_num_nested_critical_sections = 0;

int lf_disable_interrupts_nested() {
  // For the single-threaded path, disable interrupts first then increment
  // the nesting counter to avoid preemption windows on this core.
  intr_disable();
  _lf_num_nested_critical_sections++;
  return 0;
}

int lf_enable_interrupts_nested() {
  if (_lf_num_nested_critical_sections <= 0) {
    return 1;
  }

  if (--_lf_num_nested_critical_sections == 0) {
    intr_enable();
  }
  return 0;
}

int _lf_single_threaded_notify_of_event() {
  _lf_async_event = true;
  return 0;
}
#else // multi threaded Patmos implementation

/* Dynamically allocate per-core nesting counters based on get_cpucnt().
 * This avoids a hard-coded upper bound and prevents accidental aliasing
 * of core IDs to index 0 if the platform reports more cores than the
 * compile-time constant. Allocation happens once during validation. */
static volatile int* _lf_num_nested_critical_sections_by_core = NULL;

void free_lf_patmos_core_configuration(void) {
  free((void*)_lf_num_nested_critical_sections_by_core);
  _lf_num_nested_critical_sections_by_core = NULL;
}

void initialize_lf_patmos_core_configuration(void) {
  if (_lf_num_nested_critical_sections_by_core != NULL) {
    return;
  }
  int cpucnt = (int)get_cpucnt();
  assert(cpucnt > 0);
  /* The runtime frees this after its termination cleanup has completed. */
  _lf_num_nested_critical_sections_by_core = (volatile int*)calloc((size_t)cpucnt, sizeof(int));
  assert(_lf_num_nested_critical_sections_by_core != NULL);
}

static inline volatile int* _lf_current_core_nested_counter() {
  return &_lf_num_nested_critical_sections_by_core[(int)get_cpuid()];
}

// Global (cross-core) lock used to make the outermost critical section
// mutually exclusive across Patmos cores. The lock is acquired only on the
// 0 -> 1 transition and released only on the 1 -> 0 transition.
static pthread_mutex_t _lf_patmos_global_lock = PTHREAD_MUTEX_INITIALIZER;

int lf_disable_interrupts_nested() {
  // Disable interrupts first and increment the per-core nesting counter.
  intr_disable();
  volatile int* nested_counter = _lf_current_core_nested_counter();
  if ((*nested_counter)++ == 0) {
    int result;
    while ((result = pthread_mutex_trylock(&_lf_patmos_global_lock)) == EBUSY) {
      // Busy-wait until the lock is released by the owning core.
    }
    assert(result == 0);
  }
  return 0;
}

int lf_enable_interrupts_nested() {
  volatile int* nested_counter = _lf_current_core_nested_counter();
  if (*nested_counter <= 0) {
    return 1;
  }

  if (--(*nested_counter) == 0) {
    pthread_mutex_unlock(&_lf_patmos_global_lock);
    intr_enable();
  }
  return 0;
}

int lf_available_cores() { return (int)get_cpucnt(); }

lf_thread_t lf_thread_self() {
  lf_thread_t self;
  memset(&self, 0, sizeof(self));
  self.cpuid = (int)get_cpuid();
  return self;
}

int lf_thread_create(lf_thread_t* thread, void* (*lf_thread)(void*), void* arguments) {
  assert(thread != NULL);
  // Patmos Newlib's pthread_create() reserves an unused core and starts the
  // new pthread there. Threads stay on that core, so get_cpuid() is stable.
  int result = pthread_create(&thread->handle, NULL, lf_thread, arguments);
  if (result == 0) {
    thread->cpuid = thread->handle.cpuid;
  }
  return result;
}

int lf_thread_join(lf_thread_t thread, void** thread_return) {
  // Patmos pthread_join does not reliably populate the thread return-value
  // slot. Give it valid storage, but do not expose the unreliable value.
  void* ignored_return = NULL;
  int result = pthread_join(thread.handle, &ignored_return);
  if (thread_return != NULL) {
    *thread_return = NULL;
  }
  return result;
}

// Patmos pthreads are assigned to a specific core by pthread_create(). Since
// they do not migrate, the hardware core ID is also a stable logical thread ID.
int lf_thread_id() { return (int)get_cpuid(); }

void initialize_lf_thread_id() {}

/* Thread scheduling configuration is not supported on Patmos. */
int lf_thread_set_cpu(lf_thread_t thread, size_t cpu_number) {
  // Patmos pthreads are pinned at creation; moving one to another core is not
  // supported. Report success when it is already on the requested core.
  return cpu_number == (size_t)thread.cpuid ? 0 : -1;
}

int lf_thread_set_priority(lf_thread_t thread, int priority) {
  (void)thread;
  (void)priority;
  return -1;
}

int lf_thread_set_scheduling_policy(lf_thread_t thread, lf_scheduling_policy_t* policy) {
  (void)thread;
  (void)policy;
  return -1;
}

/* Core-count validation happens in initialize_lf_patmos_core_configuration(). */

int lf_mutex_init(lf_mutex_t* mutex) {
  int result;
  pthread_mutexattr_t attr;

  assert(mutex != NULL);

  result = pthread_mutexattr_init(&attr);
  if (result != 0) {
    return result;
  }

  result = pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
  if (result != 0) {
    pthread_mutexattr_destroy(&attr);
    return result;
  }

  result = pthread_mutex_init((pthread_mutex_t*)mutex, &attr);
  pthread_mutexattr_destroy(&attr);
  return result;
}

int lf_mutex_lock(lf_mutex_t* mutex) {
  assert(mutex != NULL);
  return pthread_mutex_lock((pthread_mutex_t*)mutex);
}

int lf_mutex_unlock(lf_mutex_t* mutex) {
  assert(mutex != NULL);
  return pthread_mutex_unlock((pthread_mutex_t*)mutex);
}

int lf_cond_init(lf_cond_t* cond, lf_mutex_t* mutex) {
  assert(cond != NULL);
  assert(mutex != NULL);
  cond->mutex = mutex;
  return pthread_cond_init((pthread_cond_t*)&cond->condition, NULL);
}

int lf_cond_signal(lf_cond_t* cond) {
  assert(cond != NULL);
  return pthread_cond_signal((pthread_cond_t*)&cond->condition);
}

int lf_cond_broadcast(lf_cond_t* cond) {
  assert(cond != NULL);
  return pthread_cond_broadcast((pthread_cond_t*)&cond->condition);
}

int lf_cond_wait(lf_cond_t* cond) {
  assert(cond != NULL);
  assert(cond->mutex != NULL);
  return pthread_cond_wait((pthread_cond_t*)&cond->condition, (pthread_mutex_t*)cond->mutex);
}

int _lf_cond_timedwait(lf_cond_t* cond, instant_t wakeup_time) {
  struct timespec ts;
  int rc;

  assert(cond != NULL);
  assert(cond->mutex != NULL);

  instant_t now;
  _lf_clock_gettime(&now);

  if (now >= wakeup_time) {
    return LF_TIMEOUT;
  }

  // Patmos instants are relative to the CPU counter, while a default
  // pthread condition variable expects an absolute CLOCK_REALTIME deadline.
  // Convert the remaining Patmos duration into that clock's domain.
  instant_t remaining = wakeup_time - now;
  rc = clock_gettime(CLOCK_REALTIME, &ts);
  if (rc != 0) {
    return rc;
  }
  ts.tv_sec += (time_t)(remaining / 1000000000LL);
  ts.tv_nsec += (long)(remaining % 1000000000LL);
  if (ts.tv_nsec >= 1000000000L) {
    ts.tv_sec++;
    ts.tv_nsec -= 1000000000L;
  }

  rc = pthread_cond_timedwait((pthread_cond_t*)&cond->condition, (pthread_mutex_t*)cond->mutex, &ts);
  if (rc == ETIMEDOUT) {
    return LF_TIMEOUT;
  }
  return rc;
}

#endif

#endif // PLATFORM_PATMOS
