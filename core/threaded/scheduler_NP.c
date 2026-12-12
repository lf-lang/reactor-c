/**
 * @file
 * @author Soroush Bateni
 * @author Edward A. Lee
 * @author Marten Lohstroh
 *
 * @brief Non-preemptive scheduler for the threaded runtime of the C target of Lingua Franca.
 */
#include "lf_types.h"

#if SCHEDULER == SCHED_NP || !defined(SCHEDULER)

#ifndef NUMBER_OF_WORKERS
#define NUMBER_OF_WORKERS 1
#endif // NUMBER_OF_WORKERS

#include <assert.h>

#include "low_level_platform.h"
#include "environment.h"
#include "scheduler_instance.h"
#include "scheduler_sync_tag_advance.h"
#include "scheduler.h"
#include "lf_semaphore.h"
#include "tracepoint.h"
#include "util.h"
#include "reactor_threaded.h"

#ifdef FEDERATED
#include "federate.h"
#endif

// Data specific to the NP scheduler.
typedef struct custom_scheduler_data_t {
  reaction_t** executing_reactions;
  lf_mutex_t* array_of_mutexes;
  reaction_t*** triggered_reactions;
  size_t* triggered_reactions_sizes; // Store queue sizes for bounds checking
  volatile size_t next_reaction_level;
  lf_semaphore_t* semaphore;  // Signal the maximum number of worker threads that should
                              // be executing work at the same time.  Initially 0.
                              // For example, if the scheduler releases the semaphore with a count of 4,
                              // no more than 4 worker threads should wake up to process reactions.
  int64_t worker_counts;      // The number of workers (high 32 bits) and the number of idle
                              // workers (low 32 bits), packed so that they can be read and
                              // updated atomically as a unit. This scheduler uses these instead
                              // of the number_of_workers and number_of_idle_workers fields of
                              // lf_scheduler_t because the number of workers can change at
                              // runtime (see lf_sched_add_worker() and lf_sched_remove_worker()),
                              // and a worker going idle and a worker leaving the pool must each
                              // be able to decide consistently whether all workers are idle.
  bool caller_accounted_busy; // The worker distributing reactions has already been removed from
                              // the idle count because it released an lf_async() continuation at
                              // this level. _lf_sched_notify_workers() must not count it again.
} custom_scheduler_data_t;

/** The increment of worker_counts corresponding to one worker. */
#define LF_WORKER_COUNTS_ONE_WORKER (1LL << 32)

/** Extract the number of workers from a worker_counts value. */
#define LF_WORKER_COUNTS_WORKERS(counts) ((int)((counts) >> 32))

/** Extract the number of idle workers from a worker_counts value. */
#define LF_WORKER_COUNTS_IDLE(counts) ((int)((counts) & 0xffffffffLL))

/**
 * @brief Atomically read the packed worker counts.
 */
static inline int64_t _lf_sched_load_worker_counts(lf_scheduler_t* scheduler) {
  return lf_atomic_val_compare_and_swap64(&scheduler->custom_data->worker_counts, 0, 0);
}

/////////////////// Scheduler Private API /////////////////////////

/**
 * @brief Insert 'reaction' into scheduler->triggered_reactions at the appropriate level.
 *
 * @param reaction The reaction to insert.
 */
static inline void _lf_sched_insert_reaction(lf_scheduler_t* scheduler, reaction_t* reaction) {
  size_t reaction_level = LF_LEVEL(reaction->index);
#ifdef FEDERATED
  // Lock the mutex if federated because a federate can insert reactions with
  // a level equal to the current level.
  size_t current_level = scheduler->custom_data->next_reaction_level - 1;
  // There is a race condition here where
  // `scheduler->custom_data->next_reaction_level` can change after it is
  // cached here. In that case, if the cached value is equal to
  // `reaction_level`, the cost will be an additional unnecessary mutex lock,
  // but no logic error. If the cached value is not equal to `reaction_level`,
  // it can never become `reaction_level` because the scheduler will only
  // change the `scheduler->custom_data->next_reaction_level` if it can
  // ensure that all worker threads are idle, and thus, none are triggering
  // reactions (and therefore calling this function).
  if (reaction_level == current_level) {
    LF_PRINT_DEBUG("Scheduler: Trying to lock the mutex for level %zu.", reaction_level);
    LF_MUTEX_LOCK(&scheduler->custom_data->array_of_mutexes[reaction_level]);
    LF_PRINT_DEBUG("Scheduler: Locked the mutex for level %zu.", reaction_level);
  }
  // The level index for the current level can sometimes become negative. Set
  // it back to zero before adding a reaction (otherwise worker threads will
  // not be able to see the added reaction).
  if (scheduler->indexes[reaction_level] < 0) {
    scheduler->indexes[reaction_level] = 0;
  }
#endif
  LF_ASSERT(reaction_level <= scheduler->max_reaction_level, "Reaction level %zu exceeds max %zu", reaction_level,
            scheduler->max_reaction_level);

  int reaction_q_level_index = lf_atomic_fetch_add((int*)&scheduler->indexes[reaction_level], 1);

  LF_ASSERT(reaction_q_level_index >= 0, "Negative queue index %d at level %zu", reaction_q_level_index,
            reaction_level);
  LF_ASSERT((size_t)reaction_q_level_index < scheduler->custom_data->triggered_reactions_sizes[reaction_level],
            "Queue overflow: index %d >= size %zu at level %zu", reaction_q_level_index,
            scheduler->custom_data->triggered_reactions_sizes[reaction_level], reaction_level);

  LF_PRINT_DEBUG("Scheduler: Accessing triggered reactions at the level %zu with index %d.", reaction_level,
                 reaction_q_level_index);
  ((reaction_t***)scheduler->custom_data->triggered_reactions)[reaction_level][reaction_q_level_index] = reaction;
  LF_PRINT_DEBUG("Scheduler: Index for level %zu is at %d.", reaction_level, reaction_q_level_index);
#ifdef FEDERATED
  if (reaction_level == current_level) {
    LF_MUTEX_UNLOCK(&scheduler->custom_data->array_of_mutexes[reaction_level]);
  }
#endif
}

/**
 * @brief Distribute any reaction that is ready to execute to idle worker
 * thread(s).
 *
 * @return 1 if any reaction is ready. 0 otherwise.
 */
static int _lf_sched_distribute_ready_reactions(lf_scheduler_t* scheduler) {
  // Note: All the threads are idle, which means that they are done inserting
  // reactions. Therefore, the reaction vectors can be accessed without
  // locking a mutex.
  environment_t* env = scheduler->env;
  while (scheduler->custom_data->next_reaction_level <= scheduler->max_reaction_level) {
#ifdef FEDERATED
    lf_stall_advance_level_federation(scheduler->env, scheduler->custom_data->next_reaction_level);
#endif
    size_t level = scheduler->custom_data->next_reaction_level;
    scheduler->custom_data->executing_reactions = scheduler->custom_data->triggered_reactions[level];
    LF_PRINT_DEBUG("Start of rxn queue at %zu is %p", level,
                   (void*)((reaction_t**)scheduler->custom_data->executing_reactions)[0]);

    scheduler->custom_data->next_reaction_level++;

    bool has_reactions = scheduler->custom_data->executing_reactions[0] != NULL;
    // Resume lf_async()/lf_await() continuations at this level before any higher level runs,
    // including when this level has no queued reaction. The deferred list is written only by a
    // worker executing a reaction, and this function runs only when every worker is idle. The
    // idle-count updates are full barriers, so a deferral made before that worker went idle is
    // visible here, and the empty check needs no lock. Hold the mutex across a resume so a
    // continuation cannot finish and rejoin the idle count before this worker has left it.
    int released = 0;
    if (env->async_deferred != NULL) {
      LF_MUTEX_LOCK(&env->mutex);
      released = _lf_async_release_level_locked(env, level);
      if (released > 0) {
        lf_atomic_fetch_add64(&scheduler->custom_data->worker_counts, -1);
        scheduler->custom_data->caller_accounted_busy = true;
      }
      LF_MUTEX_UNLOCK(&env->mutex);
    }

    if (has_reactions || released > 0) {
      return 1;
    }
  }

  return 0;
}

/**
 * @brief If there is work to be done, notify workers individually.
 *
 * This assumes that the caller is not holding any thread mutexes.
 */
static void _lf_sched_notify_workers(lf_scheduler_t* scheduler) {
  // Calculate the number of workers that we need to wake up, which is the
  // number of reactions enabled at this level.
  // Note: All threads are idle, unless this worker already left the idle count in order to
  // release an lf_async() continuation at this level.
  // There is no need to lock the mutex while accessing the index for the current level.
  int number_of_idle_workers = LF_WORKER_COUNTS_IDLE(_lf_sched_load_worker_counts(scheduler));
  size_t reactions_at_level = (size_t)scheduler->indexes[scheduler->custom_data->next_reaction_level - 1];
  size_t workers_to_awaken;
  if (scheduler->custom_data->caller_accounted_busy) {
    // This worker will try to run one reaction. Wake one idle worker per remaining reaction.
    scheduler->custom_data->caller_accounted_busy = false;
    size_t others = reactions_at_level > 0 ? reactions_at_level - 1 : 0;
    workers_to_awaken = LF_MIN((size_t)number_of_idle_workers, others);
    LF_PRINT_DEBUG("Scheduler: Notifying %zu workers.", workers_to_awaken);
    if (workers_to_awaken > 0) {
      lf_atomic_fetch_add64(&scheduler->custom_data->worker_counts, -(int64_t)workers_to_awaken);
      lf_semaphore_release(scheduler->custom_data->semaphore, workers_to_awaken);
    }
    return;
  }
  workers_to_awaken = LF_MIN((size_t)number_of_idle_workers, reactions_at_level);
  LF_PRINT_DEBUG("Scheduler: Notifying %zu workers.", workers_to_awaken);

  // The awakened workers, including the caller, are no longer idle.
  lf_atomic_fetch_add64(&scheduler->custom_data->worker_counts, -(int64_t)workers_to_awaken);
  LF_PRINT_DEBUG("Scheduler: New number of idle workers: %zu.", (size_t)number_of_idle_workers - workers_to_awaken);

  if (workers_to_awaken > 1) {
    // Notify all the workers except the worker thread that has called this
    // function.
    lf_semaphore_release(scheduler->custom_data->semaphore, (workers_to_awaken - 1));
  }
}

/**
 * @brief Signal all worker threads that it is time to stop.
 *
 */
static void _lf_sched_signal_stop(lf_scheduler_t* scheduler) {
  scheduler->should_stop = true;
  int number_of_workers = LF_WORKER_COUNTS_WORKERS(_lf_sched_load_worker_counts(scheduler));
  lf_semaphore_release(scheduler->custom_data->semaphore, number_of_workers - 1);
}

/**
 * @brief Advance tag or distribute reactions to worker threads.
 *
 * Advance tag if there are no reactions in the array of reaction vectors. If
 * there are such reactions, distribute them to worker threads.
 *
 * This function assumes the caller does not hold the mutex lock.
 */
static void _lf_scheduler_try_advance_tag_and_distribute(lf_scheduler_t* scheduler) {
  // Reset the index
  environment_t* env = scheduler->env;
  scheduler->indexes[scheduler->custom_data->next_reaction_level - 1] = 0;

  // Loop until it's time to stop or work has been distributed
  while (true) {
    if (scheduler->custom_data->next_reaction_level == (scheduler->max_reaction_level + 1)) {
      scheduler->custom_data->next_reaction_level = 0;
      LF_MUTEX_LOCK(&env->mutex);
      // Nothing more happening at this tag.
      LF_PRINT_DEBUG("Scheduler: Advancing tag.");
      // This worker thread will take charge of advancing tag.
      if (_lf_sched_advance_tag_locked(scheduler)) {
        LF_PRINT_DEBUG("Scheduler: Reached stop tag.");
        _lf_sched_signal_stop(scheduler);
        LF_MUTEX_UNLOCK(&env->mutex);
        break;
      }
      LF_MUTEX_UNLOCK(&env->mutex);
    }

    if (_lf_sched_distribute_ready_reactions(scheduler) > 0) {
      _lf_sched_notify_workers(scheduler);
      break;
    }
  }
}

/**
 * @brief Wait until the scheduler assigns work.
 *
 * If the calling worker thread is the last to become idle, it will call on the
 * scheduler to distribute work. Otherwise, it will wait on
 * 'scheduler->custom_data->semaphore'.
 *
 * @param worker_number The worker number of the worker thread asking for work
 * to be assigned to it.
 */
static void _lf_sched_wait_for_work(lf_scheduler_t* scheduler, size_t worker_number) {
  // Increment the number of idle workers by 1 and check if this is the last
  // worker thread to become idle. The number of workers is read in the same
  // atomic operation, so this decision is consistent with any concurrent change
  // to the number of workers by lf_sched_add_worker() or lf_sched_remove_worker().
  int64_t counts = lf_atomic_add_fetch64(&scheduler->custom_data->worker_counts, 1);
  if (LF_WORKER_COUNTS_IDLE(counts) == LF_WORKER_COUNTS_WORKERS(counts)) {
    // Last thread to go idle
    LF_PRINT_DEBUG("Scheduler: Worker %zu is the last idle thread.", worker_number);
    // Call on the scheduler to distribute work or advance tag.
    _lf_scheduler_try_advance_tag_and_distribute(scheduler);
  } else {
    // Not the last thread to become idle. Wait for work to be released.
    LF_PRINT_DEBUG("Scheduler: Worker %zu is trying to acquire the scheduling semaphore.", worker_number);
    lf_semaphore_acquire(scheduler->custom_data->semaphore);
    LF_PRINT_DEBUG("Scheduler: Worker %zu acquired the scheduling semaphore.", worker_number);
  }
}

///////////////////// Scheduler Init and Destroy API /////////////////////////

/**
 * @brief Initialize the scheduler.
 *
 * This has to be called before other functions of the scheduler can be used.
 * If the scheduler is already initialized, this will be a no-op.
 *
 * @param env Environment within which we are executing.
 * @param number_of_workers Indicate how many workers this scheduler will be
 *  managing.
 * @param option Pointer to a `sched_params_t` struct containing additional
 *  scheduler parameters.
 */
void lf_sched_init(environment_t* env, size_t number_of_workers, sched_params_t* params) {
  assert(env != GLOBAL_ENVIRONMENT);

  LF_PRINT_DEBUG("Env %u: Scheduler: Initializing with %zu workers", env->id, number_of_workers);

  // This scheduler is unique in that it requires `num_reactions_per_level` to
  // work correctly.
  if (init_sched_instance(env, &env->scheduler, number_of_workers, params)) {
    // Scheduler has not been initialized before.
    if (params == NULL || params->num_reactions_per_level == NULL) {
      lf_print_warning("Scheduler initialized with no reactions");
      return;
    }
  } else {
    // Already initialized
    return;
  }

  LF_PRINT_DEBUG("Scheduler: Max reaction level: %zu", env->scheduler->max_reaction_level);

  env->scheduler->custom_data = (custom_scheduler_data_t*)calloc(1, sizeof(custom_scheduler_data_t));

  env->scheduler->custom_data->triggered_reactions =
      (reaction_t***)calloc((env->scheduler->max_reaction_level + 1), sizeof(reaction_t**));

  env->scheduler->custom_data->triggered_reactions_sizes =
      (size_t*)calloc((env->scheduler->max_reaction_level + 1), sizeof(size_t));

  env->scheduler->custom_data->array_of_mutexes =
      (lf_mutex_t*)calloc((env->scheduler->max_reaction_level + 1), sizeof(lf_mutex_t));

  env->scheduler->custom_data->semaphore = lf_semaphore_new(0);

  // All workers start out busy (none is idle).
  env->scheduler->custom_data->worker_counts = (int64_t)number_of_workers * LF_WORKER_COUNTS_ONE_WORKER;

  env->scheduler->custom_data->next_reaction_level = 1;

  env->scheduler->indexes = (volatile int*)calloc((env->scheduler->max_reaction_level + 1), sizeof(volatile int));

  size_t queue_size = INITIAL_REACT_QUEUE_SIZE;
  for (size_t i = 0; i <= env->scheduler->max_reaction_level; i++) {
    if (params != NULL) {
      if (params->num_reactions_per_level != NULL) {
        queue_size = params->num_reactions_per_level[i];
      }
    }
    // Initialize the reaction vectors
    env->scheduler->custom_data->triggered_reactions[i] = (reaction_t**)calloc(queue_size, sizeof(reaction_t*));
    env->scheduler->custom_data->triggered_reactions_sizes[i] = queue_size;

    LF_PRINT_DEBUG("Scheduler: Initialized vector of reactions for level %zu with size %zu", i, queue_size);

    // Initialize the mutexes for the reaction vectors
    LF_MUTEX_INIT(&env->scheduler->custom_data->array_of_mutexes[i]);
  }
  env->scheduler->custom_data->executing_reactions = env->scheduler->custom_data->triggered_reactions[0];
}

/**
 * @brief Free the memory used by the scheduler.
 *
 * This must be called when the scheduler is no longer needed.
 */
void lf_sched_free(lf_scheduler_t* scheduler) {
  if (scheduler->custom_data != NULL) {
    if (scheduler->custom_data->triggered_reactions) {
      for (size_t j = 0; j <= scheduler->max_reaction_level; j++) {
        free(scheduler->custom_data->triggered_reactions[j]);
      }
      free(scheduler->custom_data->triggered_reactions);
    }
    free(scheduler->custom_data->triggered_reactions_sizes);
    free(scheduler->custom_data->array_of_mutexes);
    lf_semaphore_destroy(scheduler->custom_data->semaphore);
    free(scheduler->custom_data);
  }
}

///////////////////// Scheduler Worker API (public) /////////////////////////
/**
 * @brief Ask the scheduler for one more reaction.
 *
 * This function blocks until it can return a ready reaction for worker thread
 * 'worker_number' or it is time for the worker thread to stop and exit (where a
 * NULL value would be returned).
 *
 * @param worker_number
 * @return reaction_t* A reaction for the worker to execute. NULL if the calling
 * worker thread should exit.
 */
reaction_t* lf_sched_get_ready_reaction(lf_scheduler_t* scheduler, int worker_number) {
  // If the enclave has no reactions, return NULL.
  if (scheduler->custom_data == NULL)
    return NULL;

  // Iterate until the stop tag is reached or reaction vectors are empty
  while (!scheduler->should_stop) {
    // Calculate the current level of reactions to execute
    size_t current_level = scheduler->custom_data->next_reaction_level - 1;
    reaction_t* reaction_to_return = NULL;
#ifdef FEDERATED
    // Need to lock the mutex because federate.c could trigger reactions at
    // the current level (if there is a causality loop)
    LF_MUTEX_LOCK(&scheduler->custom_data->array_of_mutexes[current_level]);
#endif
    int current_level_q_index = lf_atomic_add_fetch((int*)&scheduler->indexes[current_level], -1);
    if (current_level_q_index >= 0) {
      LF_PRINT_DEBUG("Scheduler: Worker %d popping reaction with level %zu, index "
                     "for level: %d.",
                     worker_number, current_level, current_level_q_index);
      reaction_to_return = scheduler->custom_data->executing_reactions[current_level_q_index];
      scheduler->custom_data->executing_reactions[current_level_q_index] = NULL;
    }
#ifdef FEDERATED
    lf_mutex_unlock(&scheduler->custom_data->array_of_mutexes[current_level]);
#endif

    if (reaction_to_return != NULL) {
      // Got a reaction
      return reaction_to_return;
    }

    LF_PRINT_DEBUG("Worker %d is out of ready reactions.", worker_number);

    // Ask the scheduler for more work and wait
    tracepoint_worker_wait_starts(scheduler->env, worker_number);
    _lf_sched_wait_for_work(scheduler, worker_number);
    tracepoint_worker_wait_ends(scheduler->env, worker_number);
  }

  // It's time for the worker thread to stop and exit.
  return NULL;
}

/**
 * @brief Inform the scheduler that worker thread 'worker_number' is done
 * executing the 'done_reaction'.
 *
 * @param worker_number The worker number for the worker thread that has
 * finished executing 'done_reaction'.
 * @param done_reaction The reaction that is done.
 */
void lf_sched_done_with_reaction(size_t worker_number, reaction_t* done_reaction) {
  (void)worker_number;
  if (!lf_atomic_bool_compare_and_swap((int*)&done_reaction->status, queued, inactive)) {
    lf_print_error_and_exit("Unexpected reaction status: %d. Expected %d.", done_reaction->status, queued);
  }
}

/**
 * @brief Inform the scheduler that worker thread 'worker_number' would like to
 * trigger 'reaction' at the current tag.
 *
 * If a worker number is not available (e.g., this function is not called by a
 * worker thread), -1 should be passed as the 'worker_number'.
 *
 * This scheduler ignores the worker number.
 *
 * The scheduler will ensure that the same reaction is not triggered twice in
 * the same tag.
 *
 * @param reaction The reaction to trigger at the current tag.
 * @param worker_number The ID of the worker that is making this call. 0 should
 *  be used if there is only one worker (e.g., when the program is using the
 *  single-threaded C runtime). -1 is used for an anonymous call in a context where a
 *  worker number does not make sense (e.g., the caller is not a worker thread).
 *
 */
void lf_scheduler_trigger_reaction(lf_scheduler_t* scheduler, reaction_t* reaction, int worker_number) {
  (void)worker_number;

  if (reaction == NULL || !lf_atomic_bool_compare_and_swap((int*)&reaction->status, inactive, queued)) {
    return;
  }
  LF_PRINT_DEBUG("Scheduler: Enqueueing reaction %s, which has level %lld.", reaction->name, LF_LEVEL(reaction->index));
  _lf_sched_insert_reaction(scheduler, reaction);
}

int lf_sched_add_worker(lf_scheduler_t* scheduler) {
  // The caller is a worker executing a reaction, so it is not idle. Hence,
  // the number of idle workers is less than the number of workers both before
  // and after this increment, and no worker can conclude that it is the last to
  // go idle until the caller and the new worker have both gone idle. The new
  // worker will simply wait on the semaphore like any other idle worker.
  lf_atomic_fetch_add64(&scheduler->custom_data->worker_counts, LF_WORKER_COUNTS_ONE_WORKER);
  return 0;
}

void lf_sched_cancel_add_worker(lf_scheduler_t* scheduler) {
  // The thread was never created, so it never interacted with the scheduler.
  // The caller is still executing a reaction, so the same reasoning as in
  // lf_sched_add_worker() applies to this update.
  lf_atomic_fetch_add64(&scheduler->custom_data->worker_counts, -LF_WORKER_COUNTS_ONE_WORKER);
}

int lf_sched_remove_worker(lf_scheduler_t* scheduler) {
  // The caller is executing a reaction and is therefore not idle. Decrement the
  // number of workers. If every remaining worker is then idle, all of them are
  // waiting on the semaphore (none can have taken charge of advancing the tag,
  // because the caller was counted as a busy worker until now), so none of them
  // would notice that the tag can now advance. In that case, wake one of them:
  // it is removed from the idle count, exactly as if it had been awakened by
  // _lf_sched_notify_workers(), and it will find no reaction to execute, go idle
  // again, and then, being the last to do so, advance the tag. Both updates are
  // made in a single atomic operation so that this decision is consistent with
  // the decision made by a worker that goes idle concurrently in
  // _lf_sched_wait_for_work(): exactly one of them acts on the counts becoming
  // equal.
  while (true) {
    int64_t counts = _lf_sched_load_worker_counts(scheduler);
    int number_of_workers = LF_WORKER_COUNTS_WORKERS(counts) - 1;
    int number_of_idle_workers = LF_WORKER_COUNTS_IDLE(counts);
    bool wake_one = (number_of_idle_workers == number_of_workers && number_of_idle_workers > 0);
    int64_t new_counts = counts - LF_WORKER_COUNTS_ONE_WORKER - (wake_one ? 1 : 0);
    if (lf_atomic_bool_compare_and_swap64(&scheduler->custom_data->worker_counts, counts, new_counts)) {
      if (wake_one) {
        LF_PRINT_DEBUG("Scheduler: Worker leaving the pool wakes an idle worker to advance the tag.");
        lf_semaphore_release(scheduler->custom_data->semaphore, 1);
      }
      return 0;
    }
  }
}
#endif // SCHEDULER == SCHED_NP || !defined(SCHEDULER)
