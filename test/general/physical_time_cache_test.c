/**
 * @file
 * @brief Unit tests for the scheduler's cache of the last observed physical time.
 *
 * These tests use the real platform clock. Whether the scheduler reads the clock is
 * determined by inspecting the cached value: lf_clock_gettime() guarantees that
 * every value it returns is strictly larger than every value it returned before, so
 * an unchanged cache proves that the clock was not read.
 */
#include <assert.h>
#include <stdio.h>

#include "environment.h"
#include "low_level_platform.h"
#include "reactor_common.h"
#include "util.h"

// The runtime library contains the reactor main loop, which refers to this
// code-generated function. This unit test does not run the main loop.
void lf_create_environments(void) {}

#ifdef LF_SINGLE_THREADED
// Defined in reactor.c.
extern int wait_until(environment_t* env, instant_t wakeup_time);
#else
#include "reactor_threaded.h"
#endif

static environment_t env;

#ifndef LF_SINGLE_THREADED
static lf_mutex_t test_mutex;
static lf_cond_t test_cond;
#endif

/**
 * Call the wait function of the runtime that this test was built against.
 */
static bool wait_for(instant_t target) {
#ifdef LF_SINGLE_THREADED
  return wait_until(&env, target) == 0;
#else
  LF_MUTEX_LOCK(&test_mutex);
  bool result = wait_until(&env, target, &test_cond);
  LF_MUTEX_UNLOCK(&test_mutex);
  return result;
#endif
}

static void init_test(void) {
  env = (environment_t){0};
  env.last_observed_physical_time = NEVER;
#ifndef LF_SINGLE_THREADED
  LF_MUTEX_INIT(&test_mutex);
  LF_COND_INIT(&test_cond, &test_mutex);
#endif
}

/**
 * A logical time strictly before the cached physical time must not read the clock.
 */
static void test_no_read_when_logical_time_is_behind(void) {
  instant_t cached = lf_time_physical();
  env.last_observed_physical_time = cached;

  assert(wait_for(cached - 1));

  // Any read would have advanced the cache because lf_clock_gettime() never
  // returns the same or an earlier value twice.
  assert(env.last_observed_physical_time == cached);
}

/**
 * A logical time equal to or later than the cached physical time must read the clock.
 */
static void test_read_when_logical_time_reaches_cache(void) {
  instant_t cached = env.last_observed_physical_time;

  // The logical time equals the cached physical time.
  assert(wait_for(cached));
  assert(env.last_observed_physical_time > cached);

  cached = env.last_observed_physical_time;

  // The logical time is later than the cached physical time. The cached value came
  // from a clock read, so one nanosecond later has already been reached by the next
  // read and this must not need to sleep.
  assert(wait_for(cached + 1));
  assert(env.last_observed_physical_time > cached);
}

/**
 * If physical time is behind the requested logical time, the scheduler must read the
 * clock and wait until the requested time is reached.
 */
static void test_read_and_wait_when_logical_time_is_ahead(void) {
  instant_t target = lf_time_physical() + MSEC(5);
  env.last_observed_physical_time = NEVER;

  while (!wait_for(target)) {
    // Retry if the wait was interrupted, just as the runtime does.
  }

  assert(lf_time_physical() >= target);
}

/**
 * In fast mode, the scheduler must neither read the physical clock nor wait.
 */
static void test_fast_mode_does_not_read_or_wait(void) {
  instant_t cached = lf_time_physical();
  env.last_observed_physical_time = cached;

  fast = true;
  assert(wait_for(cached + SEC(10)));
  assert(env.last_observed_physical_time == cached);
  fast = false;
}

#ifndef LF_SINGLE_THREADED
/**
 * Wait for a short while and then signal the condition variable used by wait_until().
 */
static void* signal_after_delay(void* arg) {
  (void)arg;
  lf_sleep(MSEC(5));
  LF_MUTEX_LOCK(&test_mutex);
  LF_COND_SIGNAL(&test_cond);
  LF_MUTEX_UNLOCK(&test_mutex);
  return NULL;
}

/**
 * A signal must still interrupt a wait for a future logical time.
 */
static void test_condition_signal_interrupts_wait(void) {
  instant_t target = lf_time_physical() + SEC(5);
  env.last_observed_physical_time = NEVER;

  // Lock the mutex before creating the thread so that its signal cannot be sent
  // before wait_until() has started waiting.
  LF_MUTEX_LOCK(&test_mutex);
  lf_thread_t thread;
  assert(lf_thread_create(&thread, signal_after_delay, NULL) == 0);
  assert(!wait_until(&env, target, &test_cond));
  LF_MUTEX_UNLOCK(&test_mutex);
  assert(lf_thread_join(thread, NULL) == 0);
  assert(lf_time_physical() < target);
}
#endif

int main(void) {
  init_test();
  test_no_read_when_logical_time_is_behind();
  test_read_when_logical_time_reaches_cache();
  test_read_and_wait_when_logical_time_is_ahead();
  test_fast_mode_does_not_read_or_wait();
#ifndef LF_SINGLE_THREADED
  test_condition_signal_interrupts_wait();
#endif
  printf("physical_time_cache_test: PASS\n");
  return 0;
}
