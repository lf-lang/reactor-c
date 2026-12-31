/**
 * @file
 * @author Edward A. Lee
 * @author Marten Lohstroh
 * @author Soroush Bateni
 *
 * @brief  Runtime infrastructure for the threaded version of the C target of Lingua Franca.
 */
#if !defined LF_SINGLE_THREADED
#ifndef NUMBER_OF_WORKERS
#define NUMBER_OF_WORKERS 1
#endif // NUMBER_OF_WORKERS

#include <assert.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "lf_types.h"
#include "low_level_platform.h"
#include "reactor_threaded.h"
#include "reactor.h"
#include "scheduler.h"
#include "tag.h"
#include "environment.h"
#include "rti_local.h"
#include "reactor_common.h"
#include "watchdog.h"
#include "tracepoint.h"
#include "api/schedule.h"

#ifdef FEDERATED
#include "federate.h"
#endif

// Global variables defined in tag.c and shared across environments:
extern instant_t start_time;
extern tag_t effective_start_tag;

/**
 * The maximum amount of time a worker thread should stall
 * before checking the reaction queue again.
 * This is not currently used.
 */
#define MAX_STALL_INTERVAL MSEC(1)

/**
 * Global mutex, used for synchronizing across environments. Mainly used for token-management and tracing
 */
lf_mutex_t global_mutex;

// Defined below with the rest of the lf_async() support.
static void _lf_async_resume_all_locked(environment_t* env);

void _lf_increment_tag_barrier_locked(environment_t* env, tag_t future_tag) {
  assert(env != GLOBAL_ENVIRONMENT);

  // Check if future_tag is after stop tag.
  // This will only occur when a federate receives a timed message with
  // a tag that is after the stop tag
  if (lf_is_tag_after_stop_tag(env, future_tag)) {
    lf_print_warning("Attempting to raise a barrier after the stop tag.");
    future_tag = env->stop_tag;
  }

  // Check to see if future_tag is actually in the future.
  if (lf_tag_compare(future_tag, env->current_tag) > 0) {
    // Future tag is actually in the future.
    // See whether it is smaller than any pre-existing barrier.
    if (lf_tag_compare(future_tag, env->barrier.horizon) < 0) {
      // The future tag is smaller than the current horizon of the barrier.
      // Therefore, we should prevent logical time from reaching the
      // future tag.
      env->barrier.horizon = future_tag;
      LF_PRINT_DEBUG("Raised barrier at elapsed tag " PRINTF_TAG ".", env->barrier.horizon.time - start_time,
                     env->barrier.horizon.microstep);
    }
  } else {
    // The future_tag is not in the future.

    // One possibility is that the incoming message has violated the STP offset.
    // Another possibility is that the message is coming from a zero-delay loop,
    // and port absent reactions are waiting.

    // Prevent logical time from advancing further so that the measure of
    // STP violation properly reflects the amount of time (logical or physical)
    // that has elapsed after the incoming message would have violated the STP offset.
    env->barrier.horizon = env->current_tag;
    env->barrier.horizon.microstep++;
    LF_PRINT_DEBUG("Raised barrier at elapsed tag " PRINTF_TAG ".", env->barrier.horizon.time - start_time,
                   env->barrier.horizon.microstep);
  }
  // Increment the number of requestors
  env->barrier.requestors++;
}

void _lf_increment_tag_barrier(environment_t* env, tag_t future_tag) {
  assert(env != GLOBAL_ENVIRONMENT);
  LF_MUTEX_LOCK(&env->mutex);
  _lf_increment_tag_barrier_locked(env, future_tag);
  LF_MUTEX_UNLOCK(&env->mutex);
}

void _lf_decrement_tag_barrier_locked(environment_t* env) {
  assert(env != GLOBAL_ENVIRONMENT);
  // Decrement the number of requestors for the tag barrier.
  env->barrier.requestors--;
  // Check to see if the semaphore is negative, which indicates that
  // a mismatched call was placed for this function.
  if (env->barrier.requestors < 0) {
    lf_print_error_and_exit("Mismatched use of _lf_increment_tag_barrier()"
                            " and  _lf_decrement_tag_barrier_locked().");
  } else if (env->barrier.requestors == 0) {
    // When the semaphore reaches zero, reset the horizon to forever.
    env->barrier.horizon = FOREVER_TAG;
    // Notify waiting threads that the semaphore has reached zero.
    lf_cond_broadcast(&env->global_tag_barrier_requestors_reached_zero);
  }
  LF_PRINT_DEBUG("Barrier is at tag " PRINTF_TAG ".", env->barrier.horizon.time, env->barrier.horizon.microstep);
}

int _lf_wait_on_tag_barrier(environment_t* env, tag_t proposed_tag) {
  assert(env != GLOBAL_ENVIRONMENT);

  // Check the most common case first.
  if (env->barrier.requestors == 0)
    return 0;

  // Do not wait for tags after the stop tag
  if (lf_is_tag_after_stop_tag(env, proposed_tag)) {
    proposed_tag = env->stop_tag;
  }
  // Do not wait forever
  if (proposed_tag.time == FOREVER) {
    lf_print_warning("Global tag barrier should not handle FOREVER proposed tags.");
    return 0;
  }
  int result = 0;
  // Wait until the global barrier semaphore on logical time is zero
  // and the proposed_time is larger than or equal to the horizon.
  while (env->barrier.requestors > 0 && lf_tag_compare(proposed_tag, env->barrier.horizon) >= 0) {
    result = 1;
    LF_PRINT_LOG("Waiting on barrier for tag " PRINTF_TAG ".", proposed_tag.time - start_time, proposed_tag.microstep);
    // Wait until no requestor remains for the barrier on logical time
    lf_cond_wait(&env->global_tag_barrier_requestors_reached_zero);

    // The stop tag may have changed during the wait.
    if (lf_is_tag_after_stop_tag(env, proposed_tag)) {
      proposed_tag = env->stop_tag;
    }
  }
  LF_PRINT_LOG("Finished waiting on barrier for tag " PRINTF_TAG ".", proposed_tag.time - start_time,
               proposed_tag.microstep);
  return result;
}

void lf_set_present(lf_port_base_t* port) {
  if (!port->source_reactor)
    return;
  environment_t* env = port->source_reactor->environment;
  bool* is_present_field = &port->is_present;
  int ipfas = lf_atomic_fetch_add(&env->is_present_fields_abbreviated_size, 1);
  if (ipfas < env->is_present_fields_size) {
    env->is_present_fields_abbreviated[ipfas] = is_present_field;
  }
  *is_present_field = true;

  // Support for sparse destination multiports.
  if (port->sparse_record && port->destination_channel >= 0 && port->sparse_record->size >= 0) {
    size_t next = (size_t)lf_atomic_fetch_add(&port->sparse_record->size, 1);
    if (next >= port->sparse_record->capacity) {
      // Buffer is full. Have to revert to the classic iteration.
      port->sparse_record->size = -1;
    } else {
      port->sparse_record->present_channels[next] = port->destination_channel;
    }
  }
}

bool wait_until(instant_t wait_until_time, lf_cond_t* condition) {
  if (!fast || (wait_until_time == FOREVER && keepalive_specified)) {
    if (!fast) {
      lf_disable_timer_coalescing();
    }
    LF_PRINT_DEBUG("-------- Waiting until physical time " PRINTF_TIME, wait_until_time - start_time);
    // Check whether we actually need to wait, or if we have already passed the timepoint.
    interval_t wait_duration = wait_until_time - lf_time_physical();
    if (wait_duration < 0) {
      LF_PRINT_DEBUG("We have already passed " PRINTF_TIME ". Skipping wait.", wait_until_time);
      return true;
    }

    // We do the sleep on the cond var so we can be awakened by the
    // asynchronous scheduling of a physical action. lf_clock_cond_timedwait
    // returns 0 if it is awakened before the timeout. Hence, we want to run
    // it repeatedly until either it returns non-zero or the current
    // physical time matches or exceeds the logical time.
    if (lf_clock_cond_timedwait(condition, wait_until_time) != LF_TIMEOUT) {
      LF_PRINT_DEBUG("-------- wait_until interrupted before timeout.");

      // Wait did not time out, which means that there
      // may have been an asynchronous call to lf_schedule().
      // If there was an asynchronous call to lf_schedule(), it will have put an event on the event queue,
      // and the tag will be set to that value when that event is pulled.
      return false;
    } else {
      // Reached timeout.
      LF_PRINT_DEBUG("-------- Returned from wait, having waited " PRINTF_TIME " ns.", wait_duration);
      return true;
    }
  }
  return true;
}

tag_t get_next_event_tag(environment_t* env) {
  assert(env != GLOBAL_ENVIRONMENT);

  // Peek at the earliest event in the event queue.
  event_t* event = (event_t*)pqueue_tag_peek(env->event_q);
  tag_t next_tag = FOREVER_TAG;
  if (event != NULL) {
    // There is an event in the event queue.
    if (lf_tag_compare(event->base.tag, env->current_tag) < 0) {
      lf_print_error_and_exit("get_next_event_tag(): Earliest event on the event queue " PRINTF_TAG " is "
                              "earlier than the current tag " PRINTF_TAG ".",
                              event->base.tag.time - start_time, event->base.tag.microstep,
                              env->current_tag.time - start_time, env->current_tag.microstep);
    }

    next_tag = event->base.tag;
  }

  // If a timeout tag was given, adjust the next_tag from the
  // event tag to that timeout tag.
  if (lf_is_tag_after_stop_tag(env, next_tag)) {
    next_tag = env->stop_tag;
  }
  LF_PRINT_LOG("Earliest event on the event queue (or stop time if empty) is " PRINTF_TAG ". Event queue has size %zu.",
               next_tag.time - start_time, next_tag.microstep, pqueue_tag_size(env->event_q));
  return next_tag;
}

tag_t send_next_event_tag(environment_t* env, tag_t tag, bool wait_for_reply) {
#if defined(FEDERATED_CENTRALIZED)
  return lf_send_next_event_tag(env, tag, wait_for_reply);
#elif defined(LF_ENCLAVES)
  (void)wait_for_reply;
  return rti_next_event_tag_locked(env->enclave_info, tag);
#else
  (void)env;
  (void)wait_for_reply;
  return tag;
#endif
}

void _lf_next_locked(environment_t* env) {
  assert(env != GLOBAL_ENVIRONMENT);

#ifdef MODAL_REACTORS
  // Perform mode transitions
  _lf_handle_mode_changes(env);
#endif

  // Get the tag of the next event on the event queue.
  tag_t next_tag = get_next_event_tag(env);

#if defined LF_ENCLAVES
  // Request permission to advance time. This call might block.
  tag_t grant_tag = rti_next_event_tag_locked(env->enclave_info, next_tag);

  // If we received are granted a tag which is less than the requested tag
  // then we return and re-do the next function. We might have gotten a new
  // event on the event queue.
  if (lf_tag_compare(grant_tag, next_tag) < 0)
    return;

  // Next event might have changed while waiting for the TAG
  next_tag = get_next_event_tag(env);

  // Check for starvation. If our next tag is FOREVER_TAG now. This means that
  // we have no events on our event queue and that the RTI has granted us a TAG
  // to advance to FOREVER. I.e. all upstream enclaves have terminated and sent
  // an LTC for FOREVER. We can, in this case, terminate the current enclave.
  if (!keepalive_specified && lf_tag_compare(next_tag, FOREVER_TAG) == 0) {
    lf_set_stop_tag(env, (tag_t){.time = env->current_tag.time, .microstep = env->current_tag.microstep + 1});
    next_tag = get_next_event_tag(env);
  }
#elif defined FEDERATED_CENTRALIZED
  // In case this is in a federation with centralized coordination, notify
  // the RTI of the next earliest tag at which this federate might produce
  // an event. This function may block until it is safe to advance the current
  // tag to the next tag. Specifically, it blocks if there are upstream
  // federates. If an action triggers during that wait, it will unblock
  // and return with a time (typically) less than the next_time.
  tag_t grant_tag = send_next_event_tag(env, next_tag, true); // true means this blocks.
  while (lf_tag_compare(grant_tag, next_tag) < 0) {
    next_tag = get_next_event_tag(env);
    grant_tag = send_next_event_tag(env, next_tag, true);
  }
  // Granted tag is greater than or equal to next event tag that we sent to the RTI.
  // Since send_next_event_tag releases the mutex lock internally, we need to check
  // again for what the next tag is (e.g., the stop time could have changed).
  next_tag = get_next_event_tag(env);

  // FIXME: Do starvation analysis for centralized coordination.
  // Specifically, if the event queue is empty on *all* federates, this
  // can become known to the RTI which can then stop execution.
  // Hence, it will no longer be necessary to force keepalive to be true
  // for all federated execution. With centralized coordination, we could
  // allow keepalive to be either true or false and could get the same
  // behavior with centralized coordination as with unfederated execution.

#else // not FEDERATED_CENTRALIZED nor LF_ENCLAVES
  if (pqueue_tag_peek(env->event_q) == NULL && !keepalive_specified) {
    // There is no event on the event queue and keepalive is false.
    // No event in the queue
    // keepalive is not set so we should stop.
    // Note that federated programs with decentralized coordination always have
    // keepalive = true
    lf_set_stop_tag(env, (tag_t){.time = env->current_tag.time, .microstep = env->current_tag.microstep + 1});

    // Stop tag has changed. Need to check next_tag again.
    next_tag = get_next_event_tag(env);
  }
#endif

  // Wait for physical time to advance to the next event time (or stop time).
  // This can be interrupted if a physical action triggers (e.g., a message
  // arrives from an upstream federate or a local physical action triggers).
  while (true) {
    interval_t wait_until_time = next_tag.time;
#ifdef FEDERATED_DECENTRALIZED
    // Apply the STA, if needed.
    wait_until_time = lf_wait_until_time(next_tag);
#endif // FEDERATED_DECENTRALIZED
    LF_PRINT_LOG("Waiting until elapsed time " PRINTF_TIME ".", (wait_until_time - start_time));
    if (wait_until(wait_until_time, &env->event_q_changed)) {
      // Waited the full time.
      break;
    }
    LF_PRINT_DEBUG("_lf_next_locked(): Wait until time interrupted.");
    // Sleep was interrupted.  Check for a new next_event.
    // The interruption could also have been due to a call to lf_request_stop().
    next_tag = get_next_event_tag(env);

    // If this (possibly new) next tag is past the stop time, return.
    if (lf_is_tag_after_stop_tag(env, next_tag)) {
      return;
    }
  }
  // A wait occurs even if wait_until() returns true, which means that the
  // tag on the head of the event queue may have changed.
  next_tag = get_next_event_tag(env);

  // If this (possibly new) next tag is past the stop time, return.
  if (lf_is_tag_after_stop_tag(env, next_tag)) { // lf_tag_compare(tag, stop_tag) > 0
    return;
  }

  LF_PRINT_DEBUG("Physical time is ahead of next tag time by " PRINTF_TIME
                 ". This should be small unless -fast is used.",
                 lf_time_physical() - next_tag.time);

#ifdef FEDERATED
  // In federated execution (at least under decentralized coordination),
  // it is possible that an incoming message has been partially read,
  // enough to see its tag. To prevent it from becoming tardy, the thread
  // that is reading the message has set a barrier to prevent logical time
  // from exceeding the timestamp of the message. It will remove that barrier
  // once the complete message has been read. Also, if a federate requests
  // to stop exeuction barriers will used while reaching a consensus.
  // Here, we wait for that barrier to be removed, if appropriate.
  if (_lf_wait_on_tag_barrier(env, next_tag)) {
    // A wait actually occurred, so the next_tag may have changed again.
    next_tag = get_next_event_tag(env);
  }
#endif // FEDERATED

  // If the first event in the event queue has a tag greater than or equal to the
  // stop time, and the current tag matches the stop tag (meaning that we have already
  // executed microstep 0 at the timeout time), then we are done. The above code prevents the next_tag
  // from exceeding the stop_tag, so we have to do further checks if
  // they are equal.
  if (lf_tag_compare(next_tag, env->stop_tag) >= 0 && lf_tag_compare(env->current_tag, env->stop_tag) >= 0) {
    // If we pop anything further off the event queue with this same time or larger,
    // then it will be assigned a tag larger than the stop tag.
    return;
  }

  // At this point, finally, we have an event to process.
  // Do not advance the tag if we are at startup because events may have been
  // put on the event queue before this environment was initialized.
  tag_t start_tag = {.time = start_time, .microstep = 0};
  if (lf_tag_compare(env->current_tag, next_tag) < 0 || lf_tag_compare(next_tag, start_tag) > 0) {
    _lf_advance_tag(env, next_tag);
  }

  _lf_start_time_step(env);

  if (lf_tag_compare(env->current_tag, env->stop_tag) >= 0) {
    // Pop shutdown events
    LF_PRINT_DEBUG("Scheduling shutdown reactions.");
    _lf_trigger_shutdown_reactions(env);
  }

  // Pop all events from event_q with timestamp equal to env->current_tag,
  // extract all the reactions triggered by these events, and
  // stick them into the reaction queue.
  _lf_pop_events(env);
#ifdef FEDERATED
  lf_enqueue_port_absent_reactions(env);
  // _lf_pop_events may have set some triggers present.
  extern federate_instance_t _fed;
  lf_update_max_level(_fed.last_TAG, _fed.is_last_TAG_provisional);
#endif
}

/**
 * @brief True if stop has been requested so it doesn't get re-requested.
 */
bool lf_stop_requested = false;

// See reactor.h for docs.
void lf_request_stop(void) {
  // If a requested stop is pending, return without doing anything.
  LF_PRINT_LOG("lf_request_stop() has been called.");
  LF_MUTEX_LOCK(&global_mutex);
  if (lf_stop_requested) {
    LF_MUTEX_UNLOCK(&global_mutex);
    LF_PRINT_LOG("Ignoring redundant lf_request_stop() call.");
    return;
  }
  lf_stop_requested = true;
  LF_MUTEX_UNLOCK(&global_mutex);

  // Iterate over scheduling enclaves to find their maximum current tag
  // and set a barrier for tag advancement for each enclave.
  tag_t max_current_tag = NEVER_TAG;
  environment_t* env;
  int num_environments = _lf_get_environments(&env);
  for (int i = 0; i < num_environments; i++) {
    LF_MUTEX_LOCK(&env[i].mutex);
    if (lf_tag_compare(env[i].current_tag, max_current_tag) > 0) {
      max_current_tag = env[i].current_tag;
    }
    // Set a barrier to prevent the enclave from advancing past the so-far maximum current tag.
    _lf_increment_tag_barrier_locked(&env[i], max_current_tag);
    LF_MUTEX_UNLOCK(&env[i].mutex);
  }

#ifdef FEDERATED
  // In the federated case, the RTI might grant a
  // later stop tag than the current tag. The above code has raised
  // a barrier no greater than max_current_tag.
  if (lf_send_stop_request_to_rti(max_current_tag) != 0) {
    // Message was not sent to the RTI.
    // Decrement the barriers to reverse our previous increment.
    for (int i = 0; i < num_environments; i++) {
      LF_MUTEX_LOCK(&env[i].mutex);
      _lf_decrement_tag_barrier_locked(&env[i]);
      LF_MUTEX_UNLOCK(&env[i].mutex);
    }
  }
#else
  // In a non-federated program, the stop_tag will be the next microstep after max_current_tag.
  // Iterate over environments to set their stop tag and release their barrier.
  for (int i = 0; i < num_environments; i++) {
    LF_MUTEX_LOCK(&env[i].mutex);
    lf_set_stop_tag(&env[i], (tag_t){.time = max_current_tag.time, .microstep = max_current_tag.microstep + 1});
    // Release the barrier on tag advancement.
    _lf_decrement_tag_barrier_locked(&env[i]);

    // We signal instead of broadcast under the assumption that only
    // one worker thread can call wait_until at a given time because
    // the call to wait_until is protected by a mutex lock
    lf_cond_signal(&env->event_q_changed);
    LF_MUTEX_UNLOCK(&env[i].mutex);
  }
#endif
}

void _lf_trigger_reaction(environment_t* env, reaction_t* reaction, int worker_number) {
  assert(env != GLOBAL_ENVIRONMENT);

#ifdef MODAL_REACTORS
  // Check if reaction is disabled by mode inactivity
  if (_lf_mode_is_active(reaction->mode)) {
#endif
    lf_scheduler_trigger_reaction(env->scheduler, reaction, worker_number);
#ifdef MODAL_REACTORS
  } else { // Suppress reaction by preventing entering reaction queue
    LF_PRINT_DEBUG("Suppressing downstream reaction %s due inactivity of mode %s.", reaction->name,
                   reaction->mode->name);
  }
#endif
}

/**
 * Perform the necessary operations before tag (0,0) can be processed.
 *
 * This includes injecting any reactions triggered at (0,0), initializing timers,
 * and for the federated execution, waiting for a proper coordinated start.
 *
 * This assumes the mutex lock is held by the caller.
 * @param env Environment within which we are executing.
 */
static void _lf_initialize_start_tag(environment_t* env) {
  assert(env != GLOBAL_ENVIRONMENT);

  // Add reactions invoked at tag (0,0) (including startup reactions) to the reaction queue
  _lf_trigger_startup_reactions(env);

#if defined FEDERATED
  // If env is the environment for the top-level enclave, then initialize the federate.
  environment_t* top_level_env;
  _lf_get_environments(&top_level_env);
  if (env == top_level_env) {
    // Reset status fields before talking to the RTI to set network port
    // statuses to unknown
    lf_reset_status_fields_on_input_port_triggers();

    // Get a start_time and effective_start_tag from the RTI
    lf_synchronize_with_other_federates(); // Resets start_time in federated execution according to the RTI.
  }

  // The start time will likely have changed. Adjust the current tag and stop tag.
  env->current_tag = effective_start_tag;
  env->start_tag = effective_start_tag;
  if (duration >= 0LL) {
    // A duration has been specified. Recalculate the stop time.
    env->stop_tag = ((tag_t){.time = start_time + duration, .microstep = 0});
  }

#if defined FEDERATED_DECENTRALIZED
  bool timers_triggered_at_start = _lf_initialize_timers(env);

  // If we have a non-zero STA offset, then we need to allow messages to arrive
  // at the start time.  To avoid spurious STP violations, we temporarily
  // set the current time back to just prior to the start time.
  env->current_tag.time -= 1;
#else
  _lf_initialize_timers(env);
  // For other than federated decentralized execution, there is no lf_fed_STA_offset variable defined.
  // To use uniform code below, we define it here as a local variable.
  instant_t lf_fed_STA_offset = 0;
#endif
  LF_PRINT_LOG("Waiting for start time " PRINTF_TIME ".", effective_start_tag.time);

  // Wait until the effective start time. This is required for federates because the startup procedure
  // in lf_synchronize_with_other_federates() can decide on a new start_time, or the effective start time if it is a
  // transient federate, that is larger than the current physical time.
  // This wait_until() is deliberately called after most precursor operations for tag (0,0), or effective_start_tag
  // are performed (e.g., injecting startup reactions, etc.). This has two benefits: First, the startup overheads will
  // reduce the required waiting time. Second, this call releases the mutex lock and allows other threads (specifically,
  // federate threads that handle incoming p2p messages from other federates) to hold the lock and possibly raise a tag
  // barrier.
  while (!wait_until(effective_start_tag.time, &env->event_q_changed)) {
  };
  LF_PRINT_DEBUG("Done waiting for effective start time + STA offset " PRINTF_TIME ".",
                 effective_start_tag.time + lf_fed_STA_offset);
  LF_PRINT_DEBUG("Physical time is ahead of current time by " PRINTF_TIME ". This should be close to the STA offset.",
                 lf_time_physical() - effective_start_tag.time);

  // Restore the current tag to match the effective start time.
  env->current_tag = (tag_t){.time = effective_start_tag.time, .microstep = effective_start_tag.microstep};

  // If the stop_tag is (0,0), also insert the shutdown
  // reactions. This can only happen if the timeout time
  // was set to 0.
  if (lf_tag_compare(env->current_tag, env->stop_tag) >= 0) {
    _lf_trigger_shutdown_reactions(env);
  }

#ifdef FEDERATED_DECENTRALIZED
  // In federated execution (at least under decentralized coordination),
  // it is possible that an incoming message has been partially read at (0,0),
  // enough to see its tag. To prevent it from becoming tardy, the thread
  // that is reading the message has set a barrier to prevent logical time
  // from exceeding the timestamp of the message. It will remove that barrier
  // once the complete message has been read. Here, we wait for that barrier
  // to be removed, if appropriate before proceeding to executing tag (0,0).
  _lf_wait_on_tag_barrier(env, effective_start_tag);

  // Recompute MLAA now that current_tag has been restored to the start tag.
  // While current_tag was set back by lf_fed_STA_offset (above), any incoming
  // messages would have updated last_known_status_tag on their input ports,
  // but lf_update_max_level was computed with current_tag in the past of those
  // ports' last_known_status_tag, so MLAA was left unblocked. Now that
  // current_tag is at the start tag, recompute MLAA so that any input ports
  // whose status is still unknown at the start tag block reactions until they
  // become known (or the STAA thread marks them absent).
  {
    extern federate_instance_t _fed;
    lf_update_max_level(_fed.last_TAG, _fed.is_last_TAG_provisional);
  }

  // In addition, if the earliest event on the event queue has a tag greater
  // than (0,0), then wait until the time of that tag. This prevents the runtime
  // from committing to a start time and then assuming inputs are absent.
  // Do this only if there are no startup reactions.
  if (!timers_triggered_at_start && env->startup_reactions_size == 0) {
    // There are no startup reactions, so we can wait for the earliest event on the event queue.
    tag_t next_tag = get_next_event_tag(env);
    if (next_tag.time > start_time) {
      while (!wait_until(next_tag.time, &env->event_q_changed)) {
        // Did not wait the full time. Check for a new next_tag.
        next_tag = get_next_event_tag(env);
      }
    }
  }

  lf_spawn_staa_thread();

#else  // NOT FEDERATED_DECENTRALIZED
  // Each federate executes the start tag (which is the current
  // tag). Inform the RTI of this if needed.
  send_next_event_tag(env, env->current_tag, true);
#endif // NOT FEDERATED_DECENTRALIZED

  // For messages that may have arrived while we were waiting, put
  // reactions on the reaction queue.
  _lf_pop_events(env);

#else  // NOT FEDERATED
  _lf_initialize_timers(env);

  // If the stop_tag is (0,0), also insert the shutdown
  // reactions. This can only happen if the timeout time
  // was set to 0.
  if (lf_tag_compare(env->current_tag, env->stop_tag) >= 0) {
    _lf_trigger_shutdown_reactions(env);
  }
#endif // NOT FEDERATED

// If we have scheduling enclaves. Block here until the first TAG is received.
// In federated scheduling we use PTAGs to get things started on tag (0,0) but
// those are not used with enclaves.
#if defined LF_ENCLAVES
  // If we have scheduling enclaves. We must get a TAG to the start tag.
  LF_PRINT_LOG("Env %u: Wait for the first TAG.", env->id);

  tag_t tag_granted = rti_next_event_tag_locked(env->enclave_info, env->current_tag);

  // NOTE: This used to test that the tag was the start tag, but that is not
  // guaranteed to be the case since the DNET optimization.
  LF_PRINT_LOG("Env %u: Received the first TAG: " PRINTF_TAG, env->id, tag_granted.time - start_time,
               tag_granted.microstep);
#endif

  // Set the following boolean so that other thread(s), including federated threads,
  // know that the execution has started.
  env->execution_started = true;
}

/** For logging and debugging, each worker thread is numbered. */
int worker_thread_count = 0;

/**
 * Handle deadline violation for 'reaction'.
 * The mutex should NOT be locked when this function is called. It might acquire
 * the mutex when scheduling the reactions that are triggered as a result of
 * executing the deadline violation handler on the 'reaction', if it exists.
 * @param env Environment within which we are executing.
 * @param worker_number The ID of the worker.
 * @param reaction The reaction whose deadline has been violated.
 *
 * @return true if a deadline violation occurred. false otherwise.
 */
static bool _lf_worker_handle_deadline_violation_for_reaction(environment_t* env, int worker_number,
                                                              reaction_t* reaction) {
  assert(env != GLOBAL_ENVIRONMENT);

  bool violation_occurred = false;
  // If the reaction has a deadline, compare to current physical time
  // and invoke the deadline violation reaction instead of the reaction function
  // if a violation has occurred. Note that the violation reaction will be invoked
  // at most once per logical time value. If the violation reaction triggers the
  // same reaction at the current time value, even if at a future superdense time,
  // then the reaction will be invoked and the violation reaction will not be invoked again.
  if (reaction->deadline >= 0LL) {
    // Get the current physical time.
    instant_t physical_time = lf_time_physical();
    // Check for deadline violation.
    if (reaction->deadline == 0 || physical_time > lf_time_add(env->current_tag.time, reaction->deadline)) {
      // Deadline violation has occurred.
      tracepoint_reaction_deadline_missed(env, reaction, worker_number);
      violation_occurred = true;
      // Invoke the local handler, if there is one.
      tracepoint_reaction_starts(env, reaction, worker_number);
      reaction_function_t handler = reaction->deadline_violation_handler;
      if (handler != NULL) {
        LF_PRINT_LOG("Worker %d: Deadline violation. Invoking deadline handler.", worker_number);
        (*handler)(reaction->self);

        // If the reaction produced outputs, put the resulting
        // triggered reactions into the queue or execute them directly if possible.
        schedule_output_reactions(env, reaction, worker_number, true);
        // Remove the reaction from the executing queue.
      }
      tracepoint_reaction_ends(env, reaction, worker_number);
    }
  }
  return violation_occurred;
}

/**
 * Handle STP violation for 'reaction'.
 * The mutex should NOT be locked when this function is called. It might acquire
 * the mutex when scheduling the reactions that are triggered as a result of
 * executing the STP violation handler on the 'reaction', if it exists.
 * @param env Environment within which we are executing.
 * @param worker_number The ID of the worker.
 * @param reaction The reaction whose STP offset has been violated.
 *
 * @return true if an STP violation occurred and was handled. false otherwise.
 */
static bool _lf_worker_handle_STP_violation_for_reaction(environment_t* env, int worker_number, reaction_t* reaction) {
  bool violation_occurred = false;
  // If the reaction violates the STP offset,
  // an input trigger to this reaction has been triggered at a later
  // logical time than originally anticipated. In this case, a special
  // STP handler will be invoked.
  // FIXME: Note that the STP handler will be invoked
  // at most once per logical time value. If the STP handler triggers the
  // same reaction at the current time value, even if at a future superdense time,
  // then the reaction will be invoked and the STP handler will not be invoked again.
  // However, inputs ports to a federate reactor are network port types so this possibly should
  // be disallowed.
  // @note The STP handler and the deadline handler are not mutually exclusive.
  //  In other words, both can be invoked for a reaction if it is triggered late
  //  in logical time (STP offset is violated) and also misses the constraint on
  //  physical time (deadline).
  // @note In absence of an STP handler, the is_STP_violated will be passed down the reaction
  //  chain until it is dealt with in a downstream STP handler.
  if (reaction->is_STP_violated == true && !reaction->is_an_input_reaction) {
    reaction_function_t handler = reaction->STP_handler;
    LF_PRINT_LOG("STP violation detected.");

    // Invoke the STP handler if there is one.
    if (handler != NULL) {
      LF_PRINT_LOG("Worker %d: Invoking STP violation handler.", worker_number);
      // There is a violation
      violation_occurred = true;
      (*handler)(reaction->self);

      // Reset the STP violation flag because it has been dealt with.
      // Downstream handlers should not be invoked.
      reaction->is_STP_violated = false;

      // If the reaction produced outputs, put the resulting
      // triggered reactions into the queue or execute them directly if possible.
      schedule_output_reactions(env, reaction, worker_number, true);

      // Reset the is_STP_violated because it has been dealt with
      reaction->is_STP_violated = false;
    } else {
      // The intended tag cannot be respected and there is no handler.
      // Print an error message and return true.
      // NOTE: STP violations are ignored for network input reactions, which need to
      // execute anyway.
      lf_print_error("STP violation occurred in a trigger to reaction %d, "
                     "and there is no handler.\n**** Invoking reaction at the wrong tag!",
                     reaction->number + 1); // +1 to align with diagram numbering.
    }
  }
  return violation_occurred;
}

/**
 * Handle violations for 'reaction'. Currently limited to deadline violations
 * and STP violations.
 * The mutex should NOT be locked when this function is called. It might acquire
 * the mutex when scheduling the reactions that are triggered as a result of
 * executing the deadline or STP violation handler(s) on the 'reaction', if they
 * exist.
 * @param env Environment within which we are executing.
 * @param worker_number The ID of the worker.
 * @param reaction The reaction.
 *
 * @return true if a violation occurred and was handled. false otherwise.
 */
static bool _lf_worker_handle_violations(environment_t* env, int worker_number, reaction_t* reaction) {
  // Both handlers may be invoked for the same reaction, so both checks must be evaluated.
  bool stp_violation = _lf_worker_handle_STP_violation_for_reaction(env, worker_number, reaction);
  bool deadline_violation = _lf_worker_handle_deadline_violation_for_reaction(env, worker_number, reaction);
  return stp_violation || deadline_violation;
}

/**
 * Invoke 'reaction' and schedule any resulting triggered reaction(s) on the
 * reaction queue.
 * The mutex should NOT be locked when this function is called. It might acquire
 * the mutex when scheduling the reactions that are triggered as a result of
 * executing 'reaction'.
 * @param env Environment within which we are executing.
 * @param worker_number The ID of the worker.
 * @param reaction The reaction to invoke.
 */
static void _lf_worker_invoke_reaction(environment_t* env, int worker_number, reaction_t* reaction) {
  LF_PRINT_LOG("Env %u: Worker %d: Invoking reaction %s at elapsed tag " PRINTF_TAG ".", env->id, worker_number,
               reaction->name, env->current_tag.time - start_time, env->current_tag.microstep);
  _lf_invoke_reaction(env, reaction, worker_number);

  // If the reaction produced outputs, put the resulting triggered
  // reactions into the queue or execute them immediately.
  schedule_output_reactions(env, reaction, worker_number, true);

  reaction->is_STP_violated = false;
}

/**
 * @brief The main looping logic of each LF worker thread.
 *
 * This function returns when the scheduler's lf_sched_get_ready_reaction()
 * implementation returns NULL, indicating that there are no more reactions to execute.
 *
 * This function assumes the caller does not hold the mutex lock on the environment.
 *
 * @param env Environment within which we are executing.
 * @param worker_number The number assigned to this worker thread
 */
static void _lf_worker_do_work(environment_t* env, int worker_number) {
  assert(env != GLOBAL_ENVIRONMENT);

  // Keep track of whether we have decremented the idle thread count.
  // Obtain a reaction from the scheduler that is ready to execute
  // (i.e., it is not blocked by concurrently executing reactions
  // that it depends on).
  // lf_print_snapshot(); // This is quite verbose (but very useful in debugging reaction deadlocks).
  reaction_t* current_reaction_to_execute = NULL;
#ifdef FEDERATED
  lf_stall_advance_level_federation(env, 0);
#endif
  while ((current_reaction_to_execute = lf_sched_get_ready_reaction(env->scheduler, worker_number)) != NULL) {
    // Got a reaction that is ready to run.
    LF_PRINT_DEBUG("Worker %d: Got from scheduler reaction %s: "
                   "level: %lld, is input reaction: %d, and deadline " PRINTF_TIME ".",
                   worker_number, current_reaction_to_execute->name, LF_LEVEL(current_reaction_to_execute->index),
                   current_reaction_to_execute->is_an_input_reaction, current_reaction_to_execute->deadline);

#ifdef FEDERATED_CENTRALIZED
    if (current_reaction_to_execute->is_an_input_reaction) {
      // This federate has received a tagged message with the current tag and
      // must send LTC at the current tag to confirm that the federate has successfully
      // received and processed tagged messages with the current tag.
      env->need_to_send_LTC = true;
    }
#endif // FEDERATED_CENTRALIZED

    bool violation = _lf_worker_handle_violations(env, worker_number, current_reaction_to_execute);

    if (!violation) {
      // Invoke the reaction function.
      _lf_worker_invoke_reaction(env, worker_number, current_reaction_to_execute);
    }

    LF_PRINT_DEBUG("Worker %d: Done with reaction %s.", worker_number, current_reaction_to_execute->name);

    lf_sched_done_with_reaction(worker_number, current_reaction_to_execute);
  }
}

/**
 * Worker thread for the thread pool. Its argument is the environment within which is working
 * The very first worker per environment/enclave is in charge of synchronizing with
 * the other enclaves by getting a TAG to (0,0) this might block until upstream enclaves
 * have finished tag (0,0). This is unlike federated scheduling where each federate will
 * get a PTAG to (0,0) and use network control reactions to handle upstream dependencies
 * @param arg Environment within which the worker should execute.
 */
static void* worker(void* arg) {
  initialize_lf_thread_id();
  environment_t* env = (environment_t*)arg;
  LF_MUTEX_LOCK(&env->mutex);

  int worker_number = env->worker_thread_count++;
  LF_PRINT_LOG("Env %u: Worker thread %d started.", env->id, worker_number);

  // Release mutex and start working.
  LF_MUTEX_UNLOCK(&env->mutex);
  _lf_worker_do_work(env, worker_number);
  LF_MUTEX_LOCK(&env->mutex);

  // This thread is exiting, so don't count it anymore.
  env->worker_thread_count--;

  // Any reaction still suspended in lf_async() is waiting for an event that will
  // never be processed because the program is stopping. Resume it so that its
  // thread can finish and be joined.
  _lf_async_resume_all_locked(env);

  if (env->worker_thread_count == 0) {
    // The last worker thread to exit will inform the RTI if needed.
#if defined LF_ENCLAVES
    // If we have scheduling enclaves. Then we must send a LTC of FOREVER.
    // to grant other enclaves a TAG to FOREVER.
    // TODO: Can we unify this? Preferraby also have federates send NETs
    rti_logical_tag_complete_locked(env->enclave_info, FOREVER_TAG);
#else
    // In federated execution we send a NET to the RTI. This will result in
    // giving the other federates a PTAG to FOREVER.
    send_next_event_tag(env, FOREVER_TAG, false);
#endif
  }

  lf_cond_signal(&env->event_q_changed);

  LF_PRINT_DEBUG("Worker %d: Stop requested. Exiting.", worker_number);
  LF_MUTEX_UNLOCK(&env->mutex);
  // timeout has been requested.
  return NULL;
}

int lf_add_worker_thread(environment_t* env) {
  assert(env != GLOBAL_ENVIRONMENT);
  LF_MUTEX_LOCK(&env->mutex);

  // Refuse to add a worker before the worker threads of this environment have
  // started or after they have all exited. In both cases, the caller cannot be
  // a worker thread of this environment executing a reaction, which this
  // function requires: the scheduler relies on the caller not being idle.
  // Also refuse once the scheduler has decided to stop. At that point, worker
  // threads may already be exiting, and the first one to exit snapshots
  // thread_ids and num_workers to join the others (see initialize_environments()),
  // so a thread added now might never be joined. A reaction can still be
  // executing at this point if it was suspended in lf_async() and got resumed
  // because the program is stopping.
  if (env->worker_thread_count <= 0 || env->scheduler->should_stop) {
    lf_print_error("lf_add_worker_thread() must be called from a reaction body while the program is running.");
    LF_MUTEX_UNLOCK(&env->mutex);
    return -1;
  }

  // Make room for the new thread ID.
  lf_thread_t* thread_ids = (lf_thread_t*)realloc(env->thread_ids, (env->num_workers + 1) * sizeof(lf_thread_t));
  if (thread_ids == NULL) {
    lf_print_error("lf_add_worker_thread() failed to allocate memory for a new worker thread.");
    LF_MUTEX_UNLOCK(&env->mutex);
    return -1;
  }
  env->thread_ids = thread_ids;

  // Ask the scheduler to account for one more worker. This must happen before the
  // new worker can go idle. Because the new worker begins by acquiring the
  // environment mutex, which this thread holds, it cannot interact with the
  // scheduler until this function returns, so doing this before creating the
  // thread is safe, and a scheduler that does not support this can refuse before
  // any thread is created.
  if (lf_sched_add_worker(env->scheduler) != 0) {
    lf_print_error("lf_add_worker_thread() is not supported by the scheduler in use.");
    LF_MUTEX_UNLOCK(&env->mutex);
    return -1;
  }

  int worker_number = env->num_workers;
  LF_PRINT_LOG("Env %u: Adding worker thread %d.", env->id, worker_number);
  if (lf_thread_create(&env->thread_ids[worker_number], worker, env) != 0) {
    lf_print_error("lf_add_worker_thread() could not create a new worker thread.");
    lf_sched_cancel_add_worker(env->scheduler);
    LF_MUTEX_UNLOCK(&env->mutex);
    return -1;
  }

  env->num_workers++;
  env->num_added_workers++;
  LF_MUTEX_UNLOCK(&env->mutex);
  return 0;
}

int lf_added_worker_thread_count(environment_t* env) {
  assert(env != GLOBAL_ENVIRONMENT);
  LF_MUTEX_LOCK(&env->mutex);
  int result = env->num_added_workers;
  LF_MUTEX_UNLOCK(&env->mutex);
  return result;
}

////////////////////////////////////////////////////////////////////////////////
//// lf_async() support.

/**
 * @brief Resume the specified pending lf_async() call.
 *
 * This rejoins the pool of worker threads on behalf of the resumed thread and
 * wakes it. The caller must hold the environment mutex, must have unlinked the
 * state from the environment's list of pending calls, and must be a worker that
 * is busy (executing a reaction) or exiting. Because the caller is not idle, the
 * scheduler cannot observe all workers idle between this point and the moment
 * the resumed thread, now counted as a busy worker, continues its reaction.
 * Hence the tag cannot advance in between, and no handshake with the resumed
 * thread is needed.
 */
static void _lf_async_resume_locked(environment_t* env, lf_async_state_t* state) {
  // Shutdown and the scheduler can both observe the same call. Only the first rejoins the pool.
  if (state->resumed) {
    return;
  }
  lf_sched_add_worker(env->scheduler);
  env->num_async_suspended--;
  state->resumed = true;
  LF_COND_SIGNAL(&state->resumed_cond);
}

/**
 * @brief Unlink the specified call from the environment's list of pending calls.
 *
 * The caller must hold the environment mutex. This is a no-op if the call is not on the list.
 */
static void _lf_async_unlink_locked(environment_t* env, lf_async_state_t* state) {
  lf_async_state_t** link = &env->async_waiters;
  while (*link != NULL) {
    if (*link == state) {
      *link = state->next;
      state->next = NULL;
      if (state->port != NULL) {
        lf_atomic_fetch_add(&env->num_async_port_waiters, -1);
      }
      return;
    }
    link = &(*link)->next;
  }
}

/**
 * @brief Resume every pending lf_async() call in the environment.
 *
 * This is called when the worker threads exit so that a reaction suspended in
 * lf_async() whose action will never trigger (because the program is stopping)
 * does not block forever. The caller must hold the environment mutex.
 */
static void _lf_async_resume_list_locked(environment_t* env, lf_async_state_t** list) {
  while (*list != NULL) {
    lf_async_state_t* state = *list;
    *list = state->next;
    state->next = NULL;
    _lf_async_resume_locked(env, state);
  }
}

static void _lf_async_resume_all_locked(environment_t* env) {
  for (lf_async_state_t* state = env->async_waiters; state != NULL; state = state->next) {
    if (state->port != NULL) {
      lf_atomic_fetch_add(&env->num_async_port_waiters, -1);
    }
  }
  _lf_async_resume_list_locked(env, &env->async_waiters);
  _lf_async_resume_list_locked(env, &env->async_deferred);
}

/**
 * @brief True if the event of this call's action, occurring at the current tag, resumes the call.
 *
 * A logical action resumes the call at the tag for which the call scheduled it. A physical action
 * is scheduled when the function returns, so an event that occurs before then belongs to an
 * earlier call and does not resume this one.
 */
static bool _lf_async_call_is_due(environment_t* env, lf_async_state_t* state) {
  if (state->action->trigger->is_physical) {
    return state->function_done;
  }
  return lf_tag_compare(state->resume_tag, env->current_tag) <= 0;
}

/**
 * @brief Move the specified call, which the caller has unlinked from `async_waiters`, to `async_deferred`.
 *
 * The caller must hold the environment mutex. The call continues when the scheduler enters the
 * level of its reaction (see _lf_async_release_level_locked()).
 */
static void _lf_async_defer_locked(environment_t* env, lf_async_state_t* state) {
  state->deferred = true;
  state->next = env->async_deferred;
  env->async_deferred = state;
}

void _lf_async_action_fired_locked(environment_t* env, trigger_t* trigger) {
  lf_async_state_t** link = &env->async_waiters;
  while (*link != NULL) {
    lf_async_state_t* state = *link;
    if (state->action == NULL || state->action->trigger != trigger || !_lf_async_call_is_due(env, state)) {
      link = &state->next;
      continue;
    }
    *link = state->next;
    _lf_async_defer_locked(env, state);
  }
}

void _lf_async_port_set(environment_t* env, bool* is_present) {
  LF_MUTEX_LOCK(&env->mutex);
  lf_async_state_t** link = &env->async_waiters;
  while (*link != NULL) {
    lf_async_state_t* state = *link;
    if (state->port == NULL || &state->port->is_present != is_present) {
      link = &state->next;
      continue;
    }
    *link = state->next;
    lf_atomic_fetch_add(&env->num_async_port_waiters, -1);
    _lf_async_defer_locked(env, state);
  }
  LF_MUTEX_UNLOCK(&env->mutex);
}

int _lf_async_release_level_locked(environment_t* env, size_t level) {
  // Wait for every function at this level to return before resuming any call. A resumed call is a
  // busy worker that, upon finishing, could otherwise find every worker idle while this one waits
  // (the NP scheduler counts the distributing worker as idle) and start distributing higher levels.
  // Waiting releases the mutex, so scan from the head again afterwards.
  lf_async_state_t* state = env->async_deferred;
  while (state != NULL) {
    if ((size_t)LF_LEVEL(state->reaction->index) == level && !state->function_done) {
      LF_COND_WAIT(&state->resumed_cond);
      state = env->async_deferred;
    } else {
      state = state->next;
    }
  }
  int released = 0;
  lf_async_state_t** link = &env->async_deferred;
  while (*link != NULL) {
    state = *link;
    if ((size_t)LF_LEVEL(state->reaction->index) != level) {
      link = &(*link)->next;
      continue;
    }
    *link = state->next;
    state->next = NULL;
    _lf_async_resume_locked(env, state);
    released++;
  }
  if (released > 0) {
    LF_PRINT_DEBUG("Env %u: Resuming %d async reaction(s) at level %zu.", env->id, released, level);
  }
  return released;
}

void lf_async_resume(void* action) { (void)action; }

void _lf_await_resume(void* self, void* port) {
  (void)self;
  (void)port;
}

void _lf_await(void* self, void* port) {
  // The function that lf_async() would invoke is empty, so the call is complete as soon as it
  // is suspended. It is resumed when the port is next set or, if the program stops first, by the
  // exiting workers, at the stop tag.
  lf_async_state_t state;
  _lf_async_begin(&state, self, NULL, port);
  _lf_async_end(&state);
}

/**
 * @brief Bind a physical action to the reaction that first passes it to lf_async().
 *
 * The caller must hold the environment mutex. A physical action is dedicated to one reaction.
 * The same reaction may call lf_async() on it again. Another reaction is a fatal error.
 * Logical actions, and lf_await() calls, which have no action, are not recorded.
 */
static void _lf_async_claim_physical_action(environment_t* env, lf_async_state_t* state) {
  if (state->action == NULL || !state->action->trigger->is_physical) {
    return;
  }
  for (lf_async_physical_owner_t* owner = env->async_physical_owners; owner != NULL; owner = owner->next) {
    if (owner->action == state->action) {
      if (owner->reaction != state->reaction) {
        self_base_t* base = state->self;
        int previous = owner->reaction->number;
        int current = state->reaction->number;
        LF_MUTEX_UNLOCK(&env->mutex);
        lf_print_error_and_exit("lf_async() requires a physical action to be dedicated to one reaction. In reactor "
                                "%s, reaction %d and reaction %d both use the same physical action.",
                                base->name, previous, current);
      }
      return;
    }
  }
  lf_async_physical_owner_t* owner = (lf_async_physical_owner_t*)calloc(1, sizeof(lf_async_physical_owner_t));
  if (owner == NULL) {
    LF_MUTEX_UNLOCK(&env->mutex);
    lf_print_error_and_exit("lf_async() could not record the reaction that owns a physical action.");
  }
  owner->action = state->action;
  owner->reaction = state->reaction;
  owner->next = env->async_physical_owners;
  env->async_physical_owners = owner;
}

void _lf_async_begin(lf_async_state_t* state, void* self, void* action, void* port) {
  self_base_t* base = (self_base_t*)self;
  environment_t* env = base->environment;
  assert(env != GLOBAL_ENVIRONMENT);
  // A NULL action denotes lf_await(), which is resumed when its port is set rather than by an
  // action. The port cannot be checked to belong to this reactor, because an input
  // port struct is shared with the output that feeds it.
  lf_action_base_t* action_base = (lf_action_base_t*)action;
  if (action_base != NULL) {
    if (action_base->trigger == NULL || action_base->trigger->is_timer) {
      lf_print_error_and_exit("lf_async() requires a logical or physical action.");
    }
    if (action_base->parent != base) {
      lf_print_error_and_exit("lf_async() requires an action of the reactor whose reaction is executing.");
    }
  } else if (port == NULL) {
    lf_print_error_and_exit("lf_await() requires an input port.");
  }
  if (base->executing_reaction == NULL) {
    lf_print_error_and_exit("%s must be invoked from within a reaction body.",
                            action_base == NULL ? "lf_await()" : "lf_async()");
  }
  // The scheduler queues every reaction that it gives to a worker. A reaction that is not queued is
  // being executed by the thread of an upstream reaction (see schedule_output_reactions()), which
  // would be suspended along with it. The code generator does not allow this for reactions that
  // mention lf_async() or lf_await(), but it cannot see calls made through functions defined elsewhere.
  if (base->executing_reaction->status != queued) {
    lf_print_error_and_exit("%s was called from a reaction that is executed by the thread of the upstream reaction "
                            "that triggered it. Call it directly in the reaction body.",
                            action_base == NULL ? "lf_await()" : "lf_async()");
  }
  state->self = base;
  state->reaction = base->executing_reaction;
  state->action = action_base;
  state->port = (lf_port_base_t*)port;
  state->resumed = false;
  state->function_done = false;
  state->deferred = false;
  state->resume_tag = FOREVER_TAG;
  state->event_pending = false;
  state->next = NULL;
  LF_COND_INIT(&state->resumed_cond, &env->mutex);

  // If the scheduler has already decided to stop, then this reaction is one
  // that was suspended in lf_async() and resumed because the program is
  // stopping. No further reaction will be invoked,
  // so the action would never trigger, and worker threads may already be
  // exiting, so no thread may be added (see lf_add_worker_thread()). In that
  // case, stay in the pool and do not suspend: _lf_async_end() will return as
  // soon as the function returns. Because should_stop never reverts to false,
  // _lf_async_end() will observe the same decision. Do not propagate outputs
  // either: the reaction completes at this tag, and _lf_invoke_reaction()
  // propagates them then.
  LF_MUTEX_LOCK(&env->mutex);
  _lf_async_claim_physical_action(env, state);
  state->left_pool = !env->scheduler->should_stop;
  LF_MUTEX_UNLOCK(&env->mutex);
  if (!state->left_pool) {
    return;
  }

  // Propagate outputs set with lf_set (and lf_set_array / lf_set_token) before
  // this call, and before acquiring the reactor mutex or the environment mutex
  // below. This thread is still a busy worker, so the tag cannot advance.
  // Downstream reactions are queued rather than executed in this thread, so the
  // call can proceed to the function. They run at a higher level of this same
  // tag once this thread leaves the pool below. Executing one here could lock
  // this reactor's mutex, which a previous lf_async() in this reaction may
  // already hold, or create the mutex and leave the unlock below unlocking a
  // mutex this call does not hold.
  schedule_output_reactions(env, state->reaction, lf_thread_id(), false);

  // Reactions of a reactor that uses lf_async() must be mutually exclusive, as
  // they are for reactors with watchdogs: upon resumption, the remainder of the
  // calling reaction must not execute until the reaction that resumed it has
  // completed, including the bookkeeping that _lf_invoke_reaction() performs
  // after the reaction body returns. This is ensured by the reactor mutex, which
  // is created here if the reactor does not have one. This reaction is the only
  // reaction of the reactor that can be executing, so no other thread can be
  // using the mutex field. The mutex is acquired here as _lf_invoke_reaction()
  // would have done, so that the unlock below and the lock in _lf_async_end()
  // and the unlock in _lf_invoke_reaction() upon completion are all balanced.
  // The mutex is freed along with the reactor.
  if (base->reactor_mutex == NULL) {
    base->reactor_mutex = lf_allocate(1, sizeof(lf_mutex_t), &base->allocations);
    LF_MUTEX_INIT((lf_mutex_t*)base->reactor_mutex);
    LF_MUTEX_LOCK((lf_mutex_t*)base->reactor_mutex);
  }

  // Decide whether to add a worker thread to replace this one while it is
  // suspended. Each thread previously added by lf_async() compensates for one
  // suspended call, so a new thread is needed only if all of them are already
  // compensating for other calls that are currently suspended. This keeps the
  // pool from ever shrinking below its original size, while the number of added
  // threads never exceeds the maximum number of concurrently suspended calls.
  // In particular, sequential calls share a single added thread.
  LF_MUTEX_LOCK(&env->mutex);
  bool add_thread = env->num_async_suspended >= env->num_async_threads;
  env->num_async_suspended++;
  if (add_thread) {
    // Count the thread now so that a concurrent call makes its decision based
    // on this one. The thread is created below, after releasing the mutex.
    env->num_async_threads++;
  }
  // A logical action is scheduled at this tag plus its minimum delay. Another call already
  // waiting on the same action for that same tag has scheduled the event; scheduling again would
  // push a second event to a later microstep and retrigger reactions at that microstep after the
  // continuations have run. Record the tag either way, so the one event resumes every call that
  // is due together, each at its own level.
  bool schedule_logical = false;
  if (state->action != NULL && !state->action->trigger->is_physical) {
    interval_t delay = state->action->trigger->offset;
    if (delay < 0LL) {
      delay = 0LL;
    }
    state->resume_tag = lf_delay_tag(env->current_tag, delay);
    state->event_pending = true;
    for (lf_async_state_t* candidate = env->async_waiters; candidate != NULL; candidate = candidate->next) {
      if (candidate->action == state->action && candidate->event_pending &&
          lf_tag_compare(candidate->resume_tag, state->resume_tag) == 0) {
        state->event_pending = false;
        break;
      }
    }
    schedule_logical = state->event_pending;
  }
  // Link the call before scheduling a logical action, so the action's event finds it if the
  // action's tag is reached before the function returns. Append, so the oldest call is first.
  lf_async_state_t** link = &env->async_waiters;
  while (*link != NULL) {
    link = &(*link)->next;
  }
  *link = state;
  if (state->port != NULL) {
    lf_atomic_fetch_add(&env->num_async_port_waiters, 1);
  }
  LF_MUTEX_UNLOCK(&env->mutex);
  // This thread is still counted as a busy worker, so the tag cannot advance and
  // in particular the scheduler cannot decide to stop before the thread is added.
  if (add_thread && lf_add_worker_thread(env) != 0) {
    lf_print_error_and_exit("lf_async() could not add a worker thread.");
  }

  // A logical action is scheduled now, at this tag plus its minimum delay, before the function
  // runs and before this thread leaves the pool. Leaving first would let logical time advance,
  // and the delay would be relative to that later tag. A physical action is scheduled in
  // _lf_async_end(), at the physical time at which the function returns. lf_await() has no action.
  if (schedule_logical) {
    lf_schedule(state->action, 0);
  }

  // Leave the pool of worker threads. The thread is added first (if at all) so
  // that the pool is never empty. If every remaining worker is idle at this
  // point, the scheduler wakes one of them to advance the tag.
  LF_MUTEX_LOCK(&env->mutex);
  if (lf_sched_remove_worker(env->scheduler) != 0) {
    LF_MUTEX_UNLOCK(&env->mutex);
    lf_print_error_and_exit("lf_async() is not supported by the scheduler in use.");
  }
  LF_MUTEX_UNLOCK(&env->mutex);

  // Release the reactor's mutex so that other reactions of this reactor can execute while we wait.
  LF_MUTEX_UNLOCK((lf_mutex_t*)base->reactor_mutex);
}

void _lf_async_end(lf_async_state_t* state) {
  self_base_t* base = state->self;
  environment_t* env = base->environment;

  if (!state->left_pool) {
    // The program was already stopping when the call began, so _lf_async_begin()
    // neither left the pool nor released the reactor mutex. There is nothing to
    // wait for and nothing to restore.
    return;
  }

  // The call was linked into the environment in _lf_async_begin(). If the program is already
  // stopping and the call has not been deferred, no event will resume it, so rejoin the pool and
  // continue at the stop tag. Otherwise, record that the function has returned. If a logical
  // action's tag was reached first, the scheduler is waiting at the level of the calling reaction
  // for this, which is how a logical action scheduled before the function keeps the caller at its tag.
  LF_MUTEX_LOCK(&env->mutex);
  if (!state->resumed) {
    if (env->scheduler->should_stop && !state->deferred) {
      _lf_async_unlink_locked(env, state);
      _lf_async_resume_locked(env, state);
    } else {
      state->function_done = true;
      LF_COND_SIGNAL(&state->resumed_cond);
    }
  }
  // A physical action is scheduled at the physical time at which the function returned. Its
  // event resumes this call. Scheduling may fail, for example because the time would be after the
  // stop tag. In that case we still wait below: exiting workers resume pending calls. lf_await()
  // has no action.
  bool schedule_physical = state->action != NULL && state->action->trigger->is_physical && !env->scheduler->should_stop;
  if (schedule_physical) {
    // Do not hold the mutex across lf_schedule(); it acquires the mutex itself.
    LF_MUTEX_UNLOCK(&env->mutex);
    lf_schedule(state->action, 0);
    LF_MUTEX_LOCK(&env->mutex);
  }
  // Wait until the scheduler or an exiting worker has rejoined the pool on our behalf.
  while (!state->resumed) {
    LF_COND_WAIT(&state->resumed_cond);
  }
  LF_MUTEX_UNLOCK(&env->mutex);

  // Restore the state that _lf_invoke_reaction() maintains for the reaction.
  // The continuation was released at this reaction's level, after every lower level completed,
  // or by the exiting workers. Either way the lock runs the remainder exclusively with other
  // reactions of this reactor. The scheduler does not start a higher level until this thread finishes the reaction
  // and goes idle. Reactions triggered by outputs set after this call returns have a strictly
  // greater level. See the documentation of lf_async().
  LF_MUTEX_LOCK((lf_mutex_t*)base->reactor_mutex);
  base->executing_reaction = state->reaction;
}

#ifndef NDEBUG
void lf_print_snapshot(environment_t* env) {
  assert(env != GLOBAL_ENVIRONMENT);

  if (LOG_LEVEL > LOG_LEVEL_LOG) {
    LF_PRINT_DEBUG(">>> START Snapshot");
    LF_PRINT_DEBUG("Pending:");
    // pqueue_dump(reaction_q, print_reaction); FIXME: reaction_q is not
    // accessible here
    LF_PRINT_DEBUG("Event queue size: %zu. Contents:", pqueue_tag_size(env->event_q));
    // FIXME: There is no pqueue_tag_dump now
    pqueue_tag_dump(env->event_q);
    LF_PRINT_DEBUG(">>> END Snapshot");
  }
}
#else  // NDEBUG
void lf_print_snapshot(environment_t* env) {
  (void)env;
  // Do nothing.
}
#endif // NDEBUG

/**
 * @brief Determine the number of workers.
 */
static void determine_number_of_workers(void) {
  // If _lf_number_of_workers is 0, it means that it was not provided on
  // the command-line using the --workers argument.
  if (_lf_number_of_workers == 0u) {
#if !defined(NUMBER_OF_WORKERS) || NUMBER_OF_WORKERS == 0
    // Use the number of cores on the host machine.
    _lf_number_of_workers = lf_available_cores();

// If reaction graph breadth is available. Cap number of workers
#if defined(LF_REACTION_GRAPH_BREADTH)
    if (LF_REACTION_GRAPH_BREADTH < _lf_number_of_workers) {
      _lf_number_of_workers = LF_REACTION_GRAPH_BREADTH;
    }
#endif

#else
    // Use the provided number of workers by the user
    _lf_number_of_workers = NUMBER_OF_WORKERS;
#endif
  }

#ifdef PLATFORM_PATMOS
  // Patmos pthread_create() assigns each pthread to one unused core. Keep
  // enough cores for watchdog threads and one worker that can replace a
  // suspended lf_async() call.
  unsigned int core_count = (unsigned int)lf_available_cores();
  unsigned int watchdog_count = 0u;
  unsigned int other_env_worker_count = 0u;
#ifdef NUMBER_OF_WATCHDOGS
  watchdog_count = NUMBER_OF_WATCHDOGS;
#endif
#ifdef NUMBER_OF_OTHER_ENV_WORKERS
  other_env_worker_count = NUMBER_OF_OTHER_ENV_WORKERS;
#endif
  unsigned int fixed_runtime_threads = watchdog_count + other_env_worker_count;
  if (core_count == 0u || fixed_runtime_threads >= core_count) {
    lf_print_error_and_exit("Patmos needs a core for the main worker in addition to %u watchdog and "
                            "%u secondary-environment worker threads; found %u cores.",
                            watchdog_count, other_env_worker_count, core_count);
  }
  unsigned int async_reserve = core_count > fixed_runtime_threads + 1u ? 1u : 0u;
  unsigned int reserved_cores = fixed_runtime_threads + async_reserve;
  unsigned int max_workers = core_count - reserved_cores;
  if (_lf_number_of_workers > max_workers) {
    lf_print_warning("Patmos has %u cores, %u watchdogs, and %u secondary-environment workers; "
                     "limiting the main worker count from %u to %u "
                     "to leave room for runtime support threads.",
                     core_count, watchdog_count, other_env_worker_count, _lf_number_of_workers, max_workers);
    _lf_number_of_workers = max_workers;
  }
#endif
}

/**
 * @brief Initialize the environment.
 *
 * This function is the main thread for each environment.
 * It will spawn worker threads (if there is more than one worker)
 * and then become the first worker thread. It will return only
 * when all worker threads have exited.
 *
 * @param arg The environment to initialize.
 * @return NULL.
 */
static void* initialize_environments(void* arg) {
  environment_t* env = (environment_t*)arg;

  // Initialize the watchdogs on this environment.
  _lf_initialize_watchdogs(env);

  // Initialize the start and stop tags of the environment
  environment_init_tags(env, start_time, duration);
#ifdef MODAL_REACTORS
  // Set up modal infrastructure
  _lf_initialize_modes(env);
#endif

  // Lock mutex and spawn threads. This must be done before `_lf_initialize_start_tag` since it is using
  //  a cond var
  LF_MUTEX_LOCK(&env->mutex);

  // Initialize start tag
  _lf_initialize_start_tag(env);

  LF_PRINT_LOG("Env %u: ---- Spawning %d workers.", env->id, env->num_workers);

  // The first worker thread of the environment will be
  // run on this thread, rather than creating a new thread.
  // This is important for bare-metal platforms, who can't
  // afford to have the main thread sit idle.
  env->thread_ids[0] = lf_thread_self();
  LF_PRINT_LOG("Env %u: Worker thread 0 is the main thread.", env->id);

  for (int j = 1; j < env->num_workers; j++) {
    LF_PRINT_LOG("Env %u: Spawning worker thread %d.", env->id, j);
    if (lf_thread_create(&env->thread_ids[j], worker, env) != 0) {
      lf_print_error_and_exit("Could not start thread-%u", j);
    }
  }

  // Unlock mutex and allow threads to proceed
  LF_MUTEX_UNLOCK(&env->mutex);

  // Become a worker thread.
  void* ret = worker(env);

  // Join the other worker threads, including any added at runtime by
  // lf_add_worker_thread(), which grows thread_ids and num_workers under
  // the mutex. By the time worker() returns, the stop tag has been reached and
  // no reaction is executing, so no further workers can be added, but read the
  // fields under the mutex anyway to be safe.
  LF_MUTEX_LOCK(&env->mutex);
  int num_workers_to_join = env->num_workers;
  lf_thread_t* thread_ids_to_join = env->thread_ids;
  LF_MUTEX_UNLOCK(&env->mutex);
  for (int j = 1; j < num_workers_to_join; j++) {
    void* worker_exit_status = NULL;
    int failure = lf_thread_join(thread_ids_to_join[j], &worker_exit_status);
    if (failure) {
      lf_print_error_and_exit("Env %u: Failed to join worker thread %d. Error code %d: %s", env->id, j, failure,
                              strerror(failure));
    }
    if (worker_exit_status != NULL) {
      lf_print_error("Env %u: Worker %d reports error code %p", env->id, j, worker_exit_status);
      ret = worker_exit_status;
    }
  }
  return ret;
}

/**
 * The main loop of the LF program.
 *
 * An unambiguous function name that can be called
 * by external libraries.
 *
 * Note: In target languages that use the C core library,
 * there should be an unambiguous way to execute the LF
 * program's main function that will not conflict with
 * other main functions that might get resolved and linked
 * at compile time.
 */
int lf_reactor_c_main(int argc, const char* argv[]) {
  initialize_lf_thread_id();
  // Invoke the function that optionally provides default command-line options.
  lf_set_default_command_line_options();

  // Parse command line arguments. Sets global variables like duration, fast, number_of_workers.
  if (!(process_args(default_argc, default_argv) && process_args(argc, argv))) {
    return -1;
  }

  // Register the termination function
  if (atexit(termination) != 0) {
    lf_print_warning("Failed to register termination function!");
  }
  // The above handles only "normal" termination (via a call to exit).
  // As a consequence, we need to also trap ctrl-C, which issues a SIGINT,
  // and cause it to call exit.
  signal(SIGINT, exit);
#ifdef SIGPIPE
  // Ignore SIGPIPE errors, which terminate the entire application if
  // socket write() fails because the reader has closed the socket.
  // Instead, cause an EPIPE error to be set when write() fails.
  // NOTE: The reason for a broken socket causing a SIGPIPE signal
  // instead of just having write() return an error is to robutly
  // a foo | bar pipeline where bar crashes. The default behavior
  // is for foo to also exit.
  signal(SIGPIPE, SIG_IGN);
#endif // SIGPIPE

  // Determine global number of workers based on user request and available parallelism
  determine_number_of_workers();

  // Initialize the clock through the platform API. No reading of physical time before this.
  _lf_initialize_clock();
  start_time = lf_time_physical();
  effective_start_tag = (tag_t){.time = start_time, .microstep = 0};
#ifndef FEDERATED
  // Optionally delay the start so that the starting logical time is a multiple
  // of the value given with the -m/--start-time-multiple command-line option.
  // In federated execution, this alignment is performed by the RTI instead, so
  // it is only applied here for unfederated programs.
  start_time = lf_align_to_start_time_multiple(start_time);
  lf_tracing_set_start_time(start_time);
  // If the start time has been pushed into the future to align it to a multiple,
  // sleep until that physical time before any tag (0,0) reactions execute. The
  // threaded runtime does not otherwise wait before executing the startup
  // reactions at the start tag, and this is done here, on the main thread,
  // before the worker threads are created. If the aligned start time is in the
  // future, sleep until then to keep lf_time_start()/lf_time_physical_elapsed() consistent.
  if (start_time_multiple > 0LL) {
    interval_t wait_duration = start_time - lf_time_physical();
    if (wait_duration > 0LL) {
      if (!fast) {
        lf_disable_timer_coalescing();
      }
      lf_sleep(wait_duration);
    }
  }
#endif

  LF_PRINT_DEBUG("Start time: " PRINTF_TIME "ns", start_time);

#ifdef MINIMAL_STDLIB
  lf_print_info("---- Start execution ----");
#else
  struct timespec physical_time_timespec = {start_time / BILLION, start_time % BILLION};
  struct tm* time_info = localtime(&physical_time_timespec.tv_sec);
  char buffer[80]; // Long enough to hold the formatted time string.
  // Use strftime rather than ctime because as of C23, ctime is deprecated.
  strftime(buffer, sizeof(buffer), "%a %b %d %H:%M:%S %Y", time_info);

  lf_print_info("---- Start execution on %s ---- plus %ld nanoseconds", buffer, physical_time_timespec.tv_nsec);
#endif // MINIMAL_STDLIB

  // Create and initialize the environments for each enclave
  lf_create_environments();

  // Initialize the one global mutex
  LF_MUTEX_INIT(&global_mutex);

  // Initialize the global payload and token allocation counts and the trigger table
  // as well as starting tracing subsystem
  initialize_global();

  environment_t* envs;
  int num_envs = _lf_get_environments(&envs);

#if defined LF_ENCLAVES
  initialize_local_rti(envs, num_envs);
#endif

  // Do environment-specific setup. Except for environment 0, this will be done
  // in a separate thread for each environment because it may block waiting for the
  // first TAG. Also, it will block waiting for its worker threads to exit.
  lf_thread_t* env_init_threads = (lf_thread_t*)malloc((num_envs - 1) * sizeof(lf_thread_t));
  int env_init_thread_count = 0;

  for (int i = num_envs - 1; i >= 1; i--) {
    environment_t* env = &envs[i];

    // Store the thread ID so we can join it later.
    LF_PRINT_LOG("Spawning Env %u initialization thread.", i);
    if (lf_thread_create(&env_init_threads[env_init_thread_count], initialize_environments, env) != 0) {
      lf_print_error_and_exit("Could not start environment intialization thread for Env %u", i);
    }
    env_init_thread_count++;
  }
  // For environment 0, we do the initialization here.
  // This will turn this thread into a worker thread.
  LF_PRINT_LOG("Initializing environment 0.");
  void* main_thread_exit_status = initialize_environments(envs);

  LF_PRINT_LOG("Env 0: Main thread has finished. Waiting for other worker and environment threads to exit.");

  int ret = main_thread_exit_status == NULL ? 0 : 1;

  // Wait for environment initialization threads to complete.
  LF_PRINT_LOG("Waiting for environment initialization threads to complete.");
  for (int i = 0; i < env_init_thread_count; i++) {
    void* env_init_exit_status = NULL;
    int failure = lf_thread_join(env_init_threads[i], &env_init_exit_status);
    if (failure) {
      lf_print_error("Failed to join environment %d initialization thread. Error code %d: %s", num_envs - 1 - i,
                     failure, strerror(failure));
      ret = 2;
    }
    if (env_init_exit_status != NULL) {
      lf_print_error("---- Environment %d initialization thread  reports error code %p", num_envs - 1 - i,
                     env_init_exit_status);
      ret = 1;
    }
  }
  free(env_init_threads);

  if (ret == 0) {
    LF_PRINT_LOG("---- All environment worker threads exited successfully.");
  }
  // Worker threads only write a trace buffer to disk when it is full, so the
  // records from the final tag(s) are still in memory. Flush them now, while
  // those threads have already joined and before returning from main() causes
  // the C runtime to tear the process down.
  lf_tracing_flush();
#ifdef FEDERATED
  // Leave _lf_normal_termination false. termination() then skips the
  // heap-walking cleanup, and lf_terminate_execution() does not try to
  // talk to the dead RTI. Returning from main is the single call to exit().
  if (lf_rti_has_failed()) {
    return EXIT_FAILURE;
  }
#endif
  _lf_normal_termination = true;
  return ret;
}

int lf_notify_of_event(environment_t* env) {
  assert(env != GLOBAL_ENVIRONMENT);
  return lf_cond_broadcast(&env->event_q_changed);
}

int lf_critical_section_enter(environment_t* env) {
  if (env == GLOBAL_ENVIRONMENT) {
    return lf_mutex_lock(&global_mutex);
  } else {
    return lf_mutex_lock(&env->mutex);
  }
}

int lf_critical_section_exit(environment_t* env) {
  if (env == GLOBAL_ENVIRONMENT) {
    return lf_mutex_unlock(&global_mutex);
  } else {
    return lf_mutex_unlock(&env->mutex);
  }
}
#endif
