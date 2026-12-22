/**
 * @file
 * @author Soroush Bateni
 * @author Peter Donovan
 * @author Edward A. Lee
 * @author Anirudh Rengarajsm
 * @author Chadlia Jerad
 *
 * @brief Utility functions for a federate in a federated execution.
 */

#ifdef FEDERATED
#if !defined(PLATFORM_Linux) && !defined(PLATFORM_Darwin) && !defined(PLATFORM_ZEPHYR)
#error No support for federated execution on this platform.
#endif

#include <arpa/inet.h> // inet_ntop
#include <string.h>    // Defines memset(), strnlen(), strncmp(), strncpy()
#include <stdio.h>     // Defines strerror()
#include <assert.h>
#include <errno.h>   // Defined perror(), errno
#include <strings.h> // Defines bzero().

#include "api/schedule.h"
#include "clock-sync.h"
#include "federate.h"
#include "net_common.h"
#include "net_util.h"
#include "net_abstraction.h"
#include "reactor.h"
#include "reactor_common.h"
#include "reactor_threaded.h"
#include "scheduler.h"
#include "tracepoint.h"

#ifdef FEDERATED_AUTHENTICATED
#include <openssl/hmac.h> // For HMAC-based authentication of federates.
#include <openssl/rand.h> // For secure random number generation.
#endif

// Global variables defined in tag.c:
extern instant_t start_time;
extern tag_t effective_start_tag;

// Global variable defined in reactor_common.c:
extern bool _lf_termination_executed;

// Global variables references in federate.h
lf_mutex_t lf_outbound_net_mutex;

lf_cond_t lf_port_status_changed;
tag_t temp_effective_start_tag = NEVER_TAG_INITIALIZER;

/**
 * The max level allowed to advance (MLAA) is a variable that tracks how far in the reaction
 * queue we can go until we need to wait for more network port statuses to be known.
 * Specifically, when an input port status is unknown at a tag (we don't know whether the upstream
 * federate has sent or will send a message at that tag), then the downstream federate must
 * pause before executing any reaction that depends on that port. A "level" is assigned to that
 * port by the code generator based on the overall topology of the federation. Reactions that
 * depend on the port have higher levels, whereas those with no dependence on that port have
 * lower levels.  The MLAA is a level at which the federate must block until the MLAA is
 * incremented.  It will be incremented as port statuses become known, and when all are known,
 * it will become INT_MAX and all reactions will be unblocked. In decentralized execution, the
 * MLAA is incremented by a background thread that monitors the local physical clock and
 * increments the MLAA when it is safe to assume that the port is absent, if it has not already
 * been incremented by the arrival of a message.  In centralized execution, the MLAA is used
 * only for ports that are involved in a zero-delay cycle (ZDC), and it is incremented when
 * either a message or an absent message arrives.
 */
int max_level_allowed_to_advance;

/**
 * The state of this federate instance. Each executable has exactly one federate instance,
 * and the _fed global variable refers to that instance.
 */
federate_instance_t _fed = {.number_of_inbound_p2p_connections = 0,
                            .inbound_net_listeners = NULL,
                            .number_of_outbound_p2p_connections = 0,
                            .inbound_p2p_handling_thread_id = 0,
                            .last_TAG = {.time = NEVER, .microstep = 0u},
                            .is_last_TAG_provisional = false,
                            .has_upstream = false,
                            .has_downstream = false,
                            .received_any_DNET = false,
                            .last_DNET = {.time = NEVER, .microstep = 0u},
                            .received_stop_request_from_rti = false,
                            .rti_failed = 0,
                            .resigned = 0,
                            .last_sent_LTC = {.time = NEVER, .microstep = 0u},
                            .last_sent_NET = {.time = NEVER, .microstep = 0u},
                            .last_skipped_NET = {.time = NEVER, .microstep = 0u},
                            .min_delay_from_physical_action_to_federate_output = NEVER,
                            .is_transient = false};

federation_metadata_t federation_metadata = {
    .federation_id = "Unidentified Federation", .rti_host = NULL, .rti_port = -1, .rti_user = NULL};

//////////////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////////////
// Static functions (used only internally)

/**
 * Send a time to the RTI. This acquires the lf_outbound_net_mutex.
 * @param time The time.
 */
static void send_time(instant_t time) {
  LF_PRINT_DEBUG("Sending time " PRINTF_TIME " to the RTI.", time);

  size_t bytes_to_write = MSG_TYPE_TIMESTAMP_LENGTH;
  unsigned char buffer[bytes_to_write];
  buffer[0] = MSG_TYPE_TIMESTAMP;
  encode_int64(time, &(buffer[1]));
  tag_t tag = {.time = time, .microstep = 0};
  tracepoint_federate_to_rti(send_TIMESTAMP, _lf_my_fed_id, &tag);

  LF_MUTEX_LOCK(&lf_outbound_net_mutex);
  write_to_net_fail_on_error(_fed.net_to_RTI, bytes_to_write, buffer, &lf_outbound_net_mutex,
                             "Failed to send time " PRINTF_TIME " to the RTI.", time - start_time);
  LF_MUTEX_UNLOCK(&lf_outbound_net_mutex);
}

/**
 * Send a tag to the RTI.
 * This function acquires the lf_outbound_net_mutex.
 * @param type The message type (MSG_TYPE_TAG or MSG_TYPE_NEXT_EVENT_TAG or MSG_TYPE_LATEST_TAG_CONFIRMED).
 * @param tag The tag.
 * @param trace_as_timestamp If true, trace the tag as a timestamp (send_TIMESTAMP) instead of as a tag (send_TAG).
 */
static void send_tag(unsigned char type, tag_t tag, bool trace_as_timestamp) {
  LF_PRINT_DEBUG("Sending tag " PRINTF_TAG " to the RTI.", tag.time, tag.microstep);
  size_t bytes_to_write = 1 + sizeof(instant_t) + sizeof(microstep_t);
  unsigned char buffer[bytes_to_write];
  buffer[0] = type;
  encode_tag(&(buffer[1]), tag);

  trace_event_t event_type = trace_as_timestamp ? send_TIMESTAMP : send_TAG;
  if (type == MSG_TYPE_NEXT_EVENT_TAG)
    event_type = send_NET;
  if (type == MSG_TYPE_LATEST_TAG_CONFIRMED)
    event_type = send_LTC;
  LF_MUTEX_LOCK(&lf_outbound_net_mutex);
  // The listener sets rti_failed before it acquires the environment mutex, so
  // this can be true while the caller is still on a path that expects to send.
  // A failed write calls exit() from whichever thread is sending.
  if (lf_rti_has_failed()) {
    LF_MUTEX_UNLOCK(&lf_outbound_net_mutex);
    LF_PRINT_LOG("Not sending tag " PRINTF_TAG " because the RTI has failed.", tag.time, tag.microstep);
    return;
  }
  // Trace the event when tracing is enabled
  tracepoint_federate_to_rti(event_type, _lf_my_fed_id, &tag);
  int failed = write_to_net_close_on_error(_fed.net_to_RTI, bytes_to_write, buffer);
  LF_MUTEX_UNLOCK(&lf_outbound_net_mutex);
  // Do not call exit(). The listener observes the closed socket and runs
  // handle_rti_failed_message(); a check of rti_failed here would race that.
  if (failed) {
    lf_print_error("Failed to send tag " PRINTF_TAG " to the RTI.", tag.time, tag.microstep);
    lf_atomic_bool_compare_and_swap(&_fed.rti_failed, 0, 1);
  }
}

/**
 * Return true if either the network abstraction to the RTI is broken or the network abstraction is
 * alive and the first unread byte on the network abstraction's queue is MSG_TYPE_FAILED.
 */
static bool rti_failed() { return !is_net_open(_fed.net_to_RTI); }

//////////////////////////////// Port Status Handling ///////////////////////////////////////

extern lf_action_base_t* _lf_action_table[];
extern interval_t _lf_action_delay_table[];
extern size_t _lf_action_table_size;
extern lf_action_base_t* _lf_zero_delay_cycle_action_table[];
extern size_t _lf_zero_delay_cycle_action_table_size;
extern uint16_t _lf_zero_delay_cycle_upstream_ids[];
extern bool _lf_zero_delay_cycle_upstream_disconnected[];
extern reaction_t* network_input_reactions[];
extern size_t num_network_input_reactions;
extern reaction_t* port_absent_reaction[];
extern size_t num_port_absent_reactions;
#ifdef FEDERATED_DECENTRALIZED
extern staa_t* staa_lst[];
extern size_t staa_lst_size;
#endif

/**
 * Return a pointer to the action struct for the action
 * corresponding to the specified port ID.
 * @param port_id The port ID.
 * @return A pointer to an action struct or null if the ID is out of range.
 */
static lf_action_base_t* action_for_port(int port_id) {
  if (port_id >= 0 && ((size_t)port_id) < _lf_action_table_size) {
    return _lf_action_table[port_id];
  }
  lf_print_error_and_exit("Invalid port ID: %d", port_id);
  return NULL;
}

/**
 * Update the last known status tag of all network input ports
 * to the value of `tag`, unless the provided `tag` is less
 * than the last_known_status_tag of the port. This is called when
 * a TAG signal is received from the RTI in centralized coordination.
 * If any update occurs, then this broadcasts on `lf_port_status_changed`.
 *
 * This assumes the caller holds the mutex.
 *
 * @param tag The tag on which the latest status of all network input
 *  ports is known.
 */
static void update_last_known_status_on_input_ports(tag_t tag, environment_t* env) {
  LF_PRINT_DEBUG("In update_last_known_status_on_input ports.");
  bool notify = false;
  for (size_t i = 0; i < _lf_action_table_size; i++) {
    lf_action_base_t* input_port_action = _lf_action_table[i];
    // This is called when a TAG is received.
    // But it is possible for an input port to have received already
    // a message with a larger tag (if there is an after delay on the
    // connection), in which case, the last known status tag of the port
    // is in the future and should not be rolled back. So in that case,
    // we do not update the last known status tag.
    if (lf_tag_compare(tag, input_port_action->trigger->last_known_status_tag) >= 0) {
      LF_PRINT_DEBUG("Updating the last known status tag of port %zu from " PRINTF_TAG " to " PRINTF_TAG ".", i,
                     input_port_action->trigger->last_known_status_tag.time - lf_time_start(),
                     input_port_action->trigger->last_known_status_tag.microstep, tag.time - lf_time_start(),
                     tag.microstep);
      input_port_action->trigger->last_known_status_tag = tag;
      notify = true;
    }
  }
  // NOTE: We could put a condition variable into the trigger_t
  // struct for each network input port, in which case this won't
  // be a broadcast but rather a targetted signal.
  if (notify && lf_update_max_level(tag, false)) {
    // Notify network input reactions
    lf_cond_broadcast(&lf_port_status_changed);
    // Could be blocked waiting for physical time to advance to the STA, so unblock that too.
    lf_cond_broadcast(&env->event_q_changed);
  }
}

/**
 * @brief Update the last known status tag of a network input port.
 *
 * First, if the specified tag is less than the current_tag of the top-level
 * environment, then ignore the specified tag and use the current_tag. This
 * situation can arise if a message has arrived late (an STP violation has occurred).
 *
 * If the specified tag is greater than the previous last_known_status_tag
 * of the port, then update the last_known_status_tag to the new tag.
 *
 * If the tag is equal to the previous last_known_status_tag, then
 * increment the microstep of the last_known_status_tag. This situation can
 * occur if a sequence of late messages (STP violations) are occurring all at
 * once during an execution of a logical tag.
 *
 * This function is called when a message arrives. For decentralized
 * coordination, it is also called by the background thread update_ports_from_staa_offsets
 * which uses physical time to determine when an input port can be assumed to be absent
 * if a message has not been received.
 *
 * This function assumes the caller holds the mutex on the top-level environment,
 * and, if the tag actually increases, it broadcasts on `lf_port_status_changed`.
 *
 * @param env The top-level environment, whose mutex is assumed to be held.
 * @param tag The tag on which the latest status of the specified network input port is known.
 * @param port_id The port ID.
 * @param warn If true, print a warning if the tag is less than the last known status tag of the
 * port.
 */
static void update_last_known_status_on_input_port(environment_t* env, tag_t tag, int port_id, bool warn) {
  if (lf_tag_compare(tag, env->current_tag) < 0)
    tag = env->current_tag;
  trigger_t* input_port_action = action_for_port(port_id)->trigger;
  int comparison = lf_tag_compare(tag, input_port_action->last_known_status_tag);
  if (comparison == 0)
    tag.microstep++;
  if (comparison >= 0) {
    LF_PRINT_DEBUG("Updating the last known status tag of port %d from " PRINTF_TAG " to " PRINTF_TAG ".", port_id,
                   input_port_action->last_known_status_tag.time - lf_time_start(),
                   input_port_action->last_known_status_tag.microstep, tag.time - lf_time_start(), tag.microstep);
    input_port_action->last_known_status_tag = tag;

    // Check whether this port update implies a change to MLAA, which may unblock reactions.
    // For decentralized coordination, the first argument is NEVER, so it has no effect.
    // For centralized, the arguments probably also have no effect, but the port update may.
    // Note that it would not be correct to pass `tag` as the first argument because
    // there is no guarantee that there is either a TAG or a PTAG for this time.
    // The message that triggered this to be called could be from an upstream
    // federate that is far ahead of other upstream federates in logical time.
    lf_update_max_level(_fed.last_TAG, _fed.is_last_TAG_provisional);
    lf_cond_broadcast(&lf_port_status_changed);
    lf_cond_broadcast(&env->event_q_changed);
  } else if (warn) {
    // Message arrivals should be monotonic, so this should not occur.
    lf_print_warning("Attempt to update the last known status tag " PRINTF_TAG
                     " of network input port %d to an earlier tag " PRINTF_TAG " was ignored.",
                     input_port_action->last_known_status_tag.time - lf_time_start(),
                     input_port_action->last_known_status_tag.microstep, port_id, tag.time - lf_time_start(),
                     tag.microstep);
  }
}

/**
 * @brief Mark all the input ports connected to the given federate as known to be absent until
 * FOREVER.
 *
 * This does nothing if the federate is not using decentralized coordination.
 * This function acquires the mutex on the top-level environment.
 * @param fed_id The ID of the federate.
 */
static void mark_inputs_known_absent(int fed_id) {
#ifdef FEDERATED_DECENTRALIZED
  environment_t* env;
  _lf_get_environments(&env);
  LF_MUTEX_LOCK(&env->mutex);

  // For a persistent federate, use FOREVER_TAG: it will never send again, so
  // all its input ports can be permanently marked absent.
  // For a transient federate, use env->current_tag instead: the federate may
  // rejoin later, and stamping FOREVER_TAG would permanently block its ports
  // from being updated after reconnection, causing spurious
  // "Attempt to update to earlier tag" warnings and downstream STP violations.
  // env->current_tag is the right choice because update_last_known_status_on_input_port
  // clamps upward (if tag < current_tag, it uses current_tag anyway), so passing
  // current_tag is equivalent to "absent at the current logical time" — sufficient
  // to unblock the scheduler, but small enough that any future message from the
  // rejoining federate at a tag >= current_tag will update the port normally.
  bool is_transient = _fed.upstream_fed_is_transient[fed_id];
  tag_t absent_until = is_transient ? env->current_tag : FOREVER_TAG;

  for (size_t i = 0; i < _lf_action_table_size; i++) {
    lf_action_base_t* action = _lf_action_table[i];
    // If the action is NULL, initialization was not completed.
    if (action && action->source_id == fed_id) {
      // For transients, pass warn=false: the port's last_known_status_tag may already be
      // ahead of current_tag (advanced by a prior message or the STAA thread), so the
      // update will be a no-op. That is correct and expected — no warning needed.
      update_last_known_status_on_input_port(env, absent_until, i, !is_transient);
    }
  }
  LF_MUTEX_UNLOCK(&env->mutex);
#else
  // Do nothing, except suppress unused parameter error.
  (void)fed_id;
#endif // FEDERATED_DECENTRALIZED
}

/**
 * @brief Update the last known status tag of a network input action.
 *
 * This function is similar to update_last_known_status_on_input_port, but
 * it is called when a PTAG is granted and an upstream transient federate is not
 * connected. It updates the last known status tag of the network input action
 * so that it will not wait for a message or absent message from the upstream federate.
 *
 * This function assumes the caller holds the mutex on the top-level environment,
 * and, if the tag actually increases, it broadcasts on `lf_port_status_changed`.
 *
 * @param env The top-level environment, whose mutex is assumed to be held.
 * @param action The action associated with the network input port.
 * @param tag The tag of the PTAG.
 */
static void update_last_known_status_on_action(environment_t* env, lf_action_base_t* action, tag_t tag) {
  if (lf_tag_compare(tag, env->current_tag) < 0)
    tag = env->current_tag;
  trigger_t* input_port_trigger = action->trigger;
  if (lf_tag_compare(tag, input_port_trigger->last_known_status_tag) > 0) {
    LF_PRINT_DEBUG("Updating the last known status tag of port for upstream absent transient "
                   "federate from " PRINTF_TAG " to " PRINTF_TAG ".",
                   input_port_trigger->last_known_status_tag.time - lf_time_start(),
                   input_port_trigger->last_known_status_tag.microstep, tag.time - lf_time_start(), tag.microstep);
    input_port_trigger->last_known_status_tag = tag;
  }
}

/**
 * Set the status of network port with id port_id.
 *
 * @param port_id The network port ID
 * @param status The network port status (port_status_t)
 */
static void set_network_port_status(int port_id, port_status_t status) {
  lf_action_base_t* network_input_port_action = action_for_port(port_id);
  network_input_port_action->trigger->status = status;
}

/**
 * Version of schedule_value() similar to that in reactor_common.c
 * except that it does not acquire the mutex lock and has a special
 * behavior during startup where it can inject reactions to the reaction
 * queue if execution has not started yet.
 * It is also responsible for setting the intended tag of the
 * network message based on the calculated delay.
 * This function assumes that the caller holds the mutex lock.
 *
 * This is used for handling incoming timed messages to a federate.
 *
 * @param env The environment of the federate
 * @param action The action or timer to be triggered.
 * @param tag The tag of the message received over the network.
 * @param value Dynamically allocated memory containing the value to send.
 * @param length The length of the array, if it is an array, or 1 for a
 *  scalar and 0 for no payload.
 * @return A handle to the event, or 0 if no event was scheduled, or -1 for error.
 */
static trigger_handle_t schedule_message_received_from_network_locked(environment_t* env, trigger_t* trigger, tag_t tag,
                                                                      lf_token_t* token) {
  assert(env != GLOBAL_ENVIRONMENT);

  // Return value of the function
  trigger_handle_t return_value = 0;

  // Indicates whether or not the intended tag
  // of the message (timestamp, microstep) is
  // in the future relative to the tag of this
  // federate. By default, assume it is not.
  bool message_tag_is_in_the_future = lf_tag_compare(tag, env->current_tag) > 0;
  // Assign the intended tag temporarily to restore later.
  tag_t previous_intended_tag = trigger->intended_tag;
  trigger->intended_tag = tag;

  // Calculate the extra_delay required to be passed
  // to the schedule function.
  interval_t extra_delay = tag.time - env->current_tag.time;
  if (!message_tag_is_in_the_future && env->execution_started) {
#ifdef FEDERATED_CENTRALIZED
    // If the coordination is centralized, receiving a message
    // that does not carry a timestamp that is in the future
    // would indicate a critical condition, showing that the
    // time advance mechanism is not working correctly.
    // The token was freshly allocated by _lf_new_token with ref_count 0 and was never
    // scheduled, so _lf_done_using would incorrectly treat it as already freed.
    // Use _lf_free_token directly, which handles ref_count == 0 correctly.
    _lf_free_token(token);
    LF_MUTEX_UNLOCK(&env->mutex);
    lf_print_error_and_exit("Received a message at current tag " PRINTF_TAG " that has a tag " PRINTF_TAG ". "
                            "Centralized coordination should not have tardy messages.",
                            env->current_tag.time - start_time, env->current_tag.microstep, tag.time - start_time,
                            tag.microstep);
#else
    // Set the delay back to 0
    extra_delay = 0LL;
    LF_PRINT_LOG("Calling schedule with 0 delay and intended tag " PRINTF_TAG ".",
                 trigger->intended_tag.time - start_time, trigger->intended_tag.microstep);
    return_value = lf_schedule_trigger(env, trigger, extra_delay, token);
#endif
  } else {
    // In case the message is in the future, call
    // _lf_schedule_at_tag() so that the microstep is respected.
    LF_PRINT_LOG("Received a message that is (" PRINTF_TIME " nanoseconds, " PRINTF_MICROSTEP " microsteps) "
                 "in the future.",
                 extra_delay, tag.microstep - env->current_tag.microstep);
    return_value = _lf_schedule_at_tag(env, trigger, tag, token);
  }
  trigger->intended_tag = previous_intended_tag;
  // Notify the main thread in case it is waiting for physical time to elapse.
  LF_PRINT_DEBUG("Broadcasting notification that event queue changed.");
  lf_cond_broadcast(&env->event_q_changed);
  return return_value;
}

/**
 * Return true if reactions need to be inserted directly into the reaction queue and
 * false if a call to schedule is needed (the normal case). This function handles zero-delay
 * cycles, where processing at a tag must be able to begin before all messages have arrived
 * at that tag. This returns true if the following conditions are all true:
 *
 * 1. the first reaction triggered has a level >= MLAA (a port is or will be blocked on this
 * trigger);
 * 2. the intended_tag is equal to the current tag of the environment;
 * 3. the intended_tag is greater than the last_tag of the trigger;
 * 4. the intended_tag is greater than the last_known_status_tag of the trigger;
 * 5. the execution has started (the event queue has been examined);
 * 6. the trigger is not physical;
 *
 * The comparison against the MLAA (condition 1), if true, means that there is a blocking port
 * waiting for this trigger (or possibly an earlier blocking port). For condition (2), tardy
 * messages are not scheduled now (they are already late), so if a reaction is blocked on
 * unknown status of this port, it will be unblocked with an absent. The comparison against the
 * last_tag of the trigger (condition 3) ensures that if the message is tardy but there is
 * already an earlier tardy message that has been handled (or is being handled), then we
 * don't try to handle two messages in the same tag, which is not allowed. For example, there
 * could be a case where current tag is 10 with a port absent reaction waiting, and a message
 * has arrived with intended_tag 8. This message will eventually cause the port absent reaction
 * to exit, but before that, a message with intended_tag of 9 could arrive before the port absent
 * reaction has had a chance to exit. The port status is on the other hand changed in this thread,
 * and thus, can be checked in this scenario without this race condition. The message with
 * intended_tag of 9 in this case needs to wait one microstep to be processed. The check with
 * last_known_status_tag (condition 4) deals with messages arriving with identical intended
 * tags (which should not happen). This one will be handled late (one microstep later than
 * the current tag if 1 and 2 are true).
 *
 * This function assumes the mutex is held on the environment.
 *
 * @param env The environment.
 * @param trigger The trigger.
 * @param intended_tag The intended tag.
 */
static bool handle_message_now(environment_t* env, trigger_t* trigger, tag_t intended_tag) {
  return trigger->reactions[0]->index >= ((index_t)max_level_allowed_to_advance) &&
         lf_tag_compare(intended_tag, lf_tag(env)) == 0 && lf_tag_compare(intended_tag, trigger->last_tag) > 0 &&
         lf_tag_compare(intended_tag, trigger->last_known_status_tag) > 0 && env->execution_started &&
         !trigger->is_physical;
}

/**
 * Handle a message being received from a remote federate.
 *
 * This function assumes the caller does not hold the mutex lock.
 * @param net Pointer to the network abstraction to read the message from.
 * @param fed_id The sending federate ID or -1 if the centralized coordination.
 * @return 0 for success, -1 for failure.
 */
static int handle_message(net_abstraction_t net, int fed_id) {
  (void)fed_id;
  // Read the header.
  size_t bytes_to_read = sizeof(uint16_t) + sizeof(uint16_t) + sizeof(uint32_t);
  unsigned char buffer[bytes_to_read];
  if (read_from_net_close_on_error(net, bytes_to_read, buffer)) {
    // Read failed, which means the network abstraction has been closed between reading the
    // message ID byte and here.
    return -1;
  }

  // Extract the header information.
  unsigned short port_id;
  unsigned short federate_id;
  size_t length;
  extract_header(buffer, &port_id, &federate_id, &length);
  // Check if the message is intended for this federate
  assert(_lf_my_fed_id == federate_id);
  LF_PRINT_DEBUG("Receiving message to port %d of length %zu.", port_id, length);

  // Get the triggering action for the corresponding port
  lf_action_base_t* action = action_for_port(port_id);

  // Read the payload.
  // Allocate memory for the message contents.
  unsigned char* message_contents = (unsigned char*)malloc(length);
  if (read_from_net_close_on_error(net, length, message_contents)) {
    return -1;
  }
  // Trace the event when tracing is enabled
  tracepoint_federate_from_federate(receive_P2P_MSG, _lf_my_fed_id, federate_id, NULL);
  LF_PRINT_LOG("Message received by federate: %s. Length: %zu.", message_contents, length);

  LF_PRINT_DEBUG("Calling schedule for message received on a physical connection.");
  lf_schedule_value(action, 0, message_contents, length);
  return 0;
}

/**
 * Handle a tagged message being received from a remote federate via the RTI
 * or directly from other federates.
 * This will read the tag encoded in the header
 * and calculate an offset to pass to the schedule function.
 * This function assumes the caller does not hold the mutex lock.
 * Instead of holding the mutex lock, this function calls
 * _lf_increment_tag_barrier with the tag carried in
 * the message header as an argument. This ensures that the current tag
 * will not advance to the tag of the message if it is in the future, or
 * the tag will not advance at all if the tag of the message is
 * now or in the past.
 * @param net Pointer to the network abstraction to read the message from.
 * @param fed_id The sending federate ID or -1 if the centralized coordination.
 * @return 0 on successfully reading the message, -1 on failure (e.g. due to network abstraction closed).
 */
static int handle_tagged_message(net_abstraction_t net, int fed_id) {
  // Environment is always the one corresponding to the top-level scheduling enclave.
  environment_t* env;
  _lf_get_environments(&env);

  // Read the header which contains the timestamp.
  size_t bytes_to_read =
      sizeof(uint16_t) + sizeof(uint16_t) + sizeof(uint32_t) + sizeof(instant_t) + sizeof(microstep_t);
  unsigned char buffer[bytes_to_read];
  if (read_from_net_close_on_error(net, bytes_to_read, buffer)) {
    return -1; // Read failed.
  }

  // Extract the header information.
  unsigned short port_id;
  unsigned short federate_id;
  size_t length;
  tag_t intended_tag;
  extract_timed_header(buffer, &port_id, &federate_id, &length, &intended_tag);
  // Trace the event when tracing is enabled
  if (fed_id == -1) {
    tracepoint_federate_from_rti(receive_TAGGED_MSG, _lf_my_fed_id, &intended_tag);
  } else {
    tracepoint_federate_from_federate(receive_P2P_TAGGED_MSG, _lf_my_fed_id, fed_id, &intended_tag);
  }
  // Check if the message is intended for this federate
  assert(_lf_my_fed_id == federate_id);
  LF_PRINT_DEBUG("Receiving message to port %d of length %zu.", port_id, length);

  // Get the triggering action for the corresponding port
  lf_action_base_t* action = action_for_port(port_id);

  // Record the physical time of arrival of the message
  instant_t time_of_arrival = lf_time_physical();

  if (action->trigger->is_physical) {
    // Messages sent on physical connections should be handled via handle_message().
    lf_print_error_and_exit("Received a tagged message on a physical connection.");
  }

#ifdef FEDERATED_DECENTRALIZED
  // Only applicable for federated programs with decentralized coordination:
  // For logical connections in decentralized coordination,
  // increment the barrier to prevent advancement of tag beyond
  // the received tag if possible. The following function call
  // suggests that the tag barrier be raised to the tag provided
  // by the message. If this tag is in the past, the function will cause
  // the tag to freeze at the current level.
  // If something happens, make sure to release the barrier.
  _lf_increment_tag_barrier(env, intended_tag);
#endif
  LF_PRINT_LOG("Received message on port %d with intended tag: " PRINTF_TAG ", Current tag: " PRINTF_TAG ".", port_id,
               intended_tag.time - start_time, intended_tag.microstep, lf_time_logical_elapsed(env),
               env->current_tag.microstep);

  // Read the payload.
  // Allocate memory for the message contents.
  unsigned char* message_contents = (unsigned char*)malloc(length);
  if (read_from_net_close_on_error(net, length, message_contents)) {
#ifdef FEDERATED_DECENTRALIZED
    _lf_decrement_tag_barrier_locked(env);
#endif
    free(message_contents);
    return -1; // Read failed.
  }

  // The following is only valid for string messages.
  // LF_PRINT_DEBUG("Message received: %s.", message_contents);

  LF_MUTEX_LOCK(&env->mutex);

  action->trigger->physical_time_of_arrival = time_of_arrival;
#ifdef FEDERATED_DECENTRALIZED
  // A tagged payload supersedes an idle notice: the upstream is sending again.
  action->trigger->upstream_idle = false;
#endif

  // Create a token for the message
  size_t element_size = ((token_type_t*)action)->element_size;
  size_t element_count = 0;
  if (element_size == 0) {
    // Message might be being handled by a custom serializer, e.g. in Python.
    // Treat the message as a byte array.
    element_count = length;
    element_size = 1;
  } else {
    element_count = length / element_size;
    if (length % element_size != 0) {
      // Log a warning if the payload size is not an exact multiple of element_size.
      lf_print_warning("Received message for port %d with payload length %zu bytes not a multiple "
                       "of element_size %zu; "
                       "truncating to %zu elements.",
                       port_id, (size_t)length, element_size, element_count);
    }
  }
  lf_token_t* message_token = _lf_new_token((token_type_t*)action, message_contents, element_count);

  if (handle_message_now(env, action->trigger, intended_tag)) {
    // Since the message is intended for the current tag and a port absent reaction
    // was waiting for the message, trigger the corresponding reactions for this message.

    update_last_known_status_on_input_port(env, intended_tag, port_id, true);

    LF_PRINT_LOG("Inserting reactions directly at tag " PRINTF_TAG ". "
                 "Intended tag: " PRINTF_TAG ".",
                 env->current_tag.time - lf_time_start(), env->current_tag.microstep,
                 intended_tag.time - lf_time_start(), intended_tag.microstep);
    // Only set the intended tag of the trigger if it is being executed now
    // because otherwise this may preempt the intended_tag of a previous activation
    // of the trigger.
    action->trigger->intended_tag = intended_tag;

    // This will mark the STP violation in the reaction if the message is tardy.
    _lf_insert_reactions_for_trigger(env, action->trigger, message_token);

    // Set the status of the port as present here to inform the network input
    // port absent reactions know that they no longer need to block. The reason for
    // that is because the network receiver reaction is now in the reaction queue
    // keeping the precedence order intact.
    set_network_port_status(port_id, present);
  } else {
    // If no port absent reaction is waiting for this message, or if the intended
    // tag is in the future, or the message is tardy, use schedule functions to process the message.

    tag_t actual_tag = intended_tag;
#ifdef FEDERATED_DECENTRALIZED
    // For tardy messages in decentralized coordination, we need to figure out what the actual tag
    // will be. (Centralized coordination errors out with tardy messages).
    if (lf_tag_compare(intended_tag, env->current_tag) <= 0) {
      // Message is tardy.
      actual_tag = env->current_tag;
      actual_tag.microstep++;
      // Check that this is greater than any previously scheduled event for this port.
      trigger_t* input_port_action = action_for_port(port_id)->trigger;
      if (lf_tag_compare(actual_tag, input_port_action->last_known_status_tag) <= 0) {
        actual_tag = input_port_action->last_known_status_tag;
        actual_tag.microstep++;
      }
    }
#endif // FEDERATED_DECENTRALIZED
       // The following will update the input_port_action->last_known_status_tag.
       // For decentralized coordination, this is needed to unblock the STAA.
    update_last_known_status_on_input_port(env, actual_tag, port_id, true);

    // If the current time >= stop time, discard the message.
    // But only if the stop time is not equal to the start time!
    if (lf_tag_compare(env->current_tag, env->stop_tag) >= 0 && env->execution_started) {
      lf_print_error("Received message too late. Already at stop tag.\n"
                     "    Current tag is " PRINTF_TAG " and intended tag is " PRINTF_TAG ".\n"
                     "    Discarding message and closing the network connection.",
                     env->current_tag.time - start_time, env->current_tag.microstep, intended_tag.time - start_time,
                     intended_tag.microstep);
      // The token was freshly allocated by _lf_new_token with ref_count 0 and was never
      // scheduled, so _lf_done_using would incorrectly treat it as already freed.
      // Use _lf_free_token directly, which handles ref_count == 0 correctly.
      _lf_free_token(message_token);
#ifdef FEDERATED_DECENTRALIZED
      _lf_decrement_tag_barrier_locked(env);
#endif
      // Close the connection to unblock the listener, but do not free the memory;
      // lf_terminate_execution will free it after joining the listener thread.
      close_net(net, false);
      LF_MUTEX_UNLOCK(&env->mutex);
      return -1;
    } else {
      // Need to use intended_tag here, not actual_tag, so that STP violations are detected.
      // It will become actual_tag (that is when the reactions will be invoked).
      schedule_message_received_from_network_locked(env, action->trigger, intended_tag, message_token);
    }
  }

#ifdef FEDERATED_DECENTRALIZED
  // Only applicable for federated programs with decentralized coordination
  // Finally, decrement the barrier to allow the execution to continue
  // past the raised barrier
  _lf_decrement_tag_barrier_locked(env);
#endif

  // The mutex is unlocked here after the barrier on
  // logical time has been removed to avoid
  // the need for unecessary lock and unlock
  // operations.
  LF_MUTEX_UNLOCK(&env->mutex);

  return 0;
}

#ifdef FEDERATED_DECENTRALIZED
/**
 * Latest tag at which this federate sent a same-tag zero-delay message to each
 * peer. An idle notice whose completed tag is earlier than this is stale: it was
 * sent before the peer saw the message that can wake it. NEVER_TAG means no such
 * send has happened. Accessed only while holding the top-level environment mutex.
 */
static tag_t last_zero_delay_send_tag[NUMBER_OF_FEDERATES];
static bool last_zero_delay_send_tag_ready = false;

static void ensure_last_zero_delay_send_tags(void) {
  if (last_zero_delay_send_tag_ready) {
    return;
  }
  for (int i = 0; i < NUMBER_OF_FEDERATES; i++) {
    last_zero_delay_send_tag[i] = NEVER_TAG;
  }
  last_zero_delay_send_tag_ready = true;
}

/** STAA recorded for a network input, or 0 if the action is not in staa_lst. */
static interval_t staa_of_input(lf_action_base_t* action) {
  for (size_t i = 0; i < staa_lst_size; i++) {
    staa_t* elem = staa_lst[i];
    if (elem == NULL) {
      continue;
    }
    for (size_t j = 0; j < elem->num_actions; j++) {
      if (elem->actions[j] == action) {
        return (interval_t)elem->STAA;
      }
    }
  }
  return 0;
}

/**
 * A same-tag zero-delay send can provoke a same-tag reply. Drop the idle-upstream
 * assumption on every input from that federate so MLAA waits for the reply.
 * The caller must not hold the environment mutex.
 */
static void invalidate_upstream_idle_on_send(environment_t* env, unsigned short federate, tag_t intended_tag) {
  if (federate >= NUMBER_OF_FEDERATES) {
    return;
  }
  LF_MUTEX_LOCK(&env->mutex);
  ensure_last_zero_delay_send_tags();
  if (lf_tag_compare(intended_tag, last_zero_delay_send_tag[federate]) > 0) {
    last_zero_delay_send_tag[federate] = intended_tag;
  }
  bool changed = false;
  for (size_t i = 0; i < _lf_action_table_size; i++) {
    lf_action_base_t* action = _lf_action_table[i];
    if (action->source_id != (int)federate || !action->trigger->upstream_idle) {
      continue;
    }
    action->trigger->upstream_idle = false;
    if (lf_tag_compare(env->current_tag, action->trigger->last_known_status_tag) > 0) {
      action->trigger->status = unknown;
    }
    changed = true;
  }
  if (changed) {
    LF_PRINT_DEBUG("Same-tag send to federate %u; waiting for a possible reply.", federate);
    lf_update_max_level(_fed.last_TAG, _fed.is_last_TAG_provisional);
    lf_cond_broadcast(&lf_port_status_changed);
  }
  LF_MUTEX_UNLOCK(&env->mutex);
}
#endif // FEDERATED_DECENTRALIZED

/**
 * Handle a port absent message received from a remote federate.
 * This sets the last known status tag of the specified port. In decentralized
 * coordination, if the absent tag is in the future, a dummy event is inserted
 * so an idle federate advances to that tag and can emit its own port-absent
 * messages (required to complete a zero-delay cycle).
 *
 * @param net Pointer to the network abstraction to read the message from
 * @param fed_id The sending federate ID or -1 if the centralized coordination.
 * @return 0 for success, -1 for failure to complete the read.
 */
static int handle_port_absent_message(net_abstraction_t net, int fed_id) {
  size_t bytes_to_read = sizeof(uint16_t) + sizeof(uint16_t) + sizeof(instant_t) + sizeof(microstep_t);
  unsigned char buffer[bytes_to_read];
  if (read_from_net_close_on_error(net, bytes_to_read, buffer)) {
    return -1;
  }

  // Extract the header information.
  unsigned short port_id = extract_uint16(buffer);
  // The next part of the message is the federate_id, but we don't need it.
  // unsigned short federate_id = extract_uint16(&(buffer[sizeof(uint16_t)]));
  tag_t intended_tag = extract_tag(&(buffer[sizeof(uint16_t) + sizeof(uint16_t)]));

  // Trace the event when tracing is enabled
  if (fed_id == -1) {
    tracepoint_federate_from_rti(receive_PORT_ABS, _lf_my_fed_id, &intended_tag);
  } else {
    tracepoint_federate_from_federate(receive_PORT_ABS, _lf_my_fed_id, fed_id, &intended_tag);
  }
  LF_PRINT_LOG("Handling port absent for tag " PRINTF_TAG " for port %hu of fed %d.",
               intended_tag.time - lf_time_start(), intended_tag.microstep, port_id, _lf_my_fed_id);

  // Environment is always the one corresponding to the top-level scheduling enclave.
  environment_t* env;
  _lf_get_environments(&env);

  LF_MUTEX_LOCK(&env->mutex);

  // Unlike update_last_known_status_on_input_port, here we do not clamp a late absent
  // up to current_tag, and we set the port status to absent if the intended tag is
  // equal to the current tag. Absence at an earlier tag does not imply absence at the
  // current tag; clamping would unblock MLAA too early and let downstream reactions
  // run before a present/absent for this tag arrives.
  trigger_t* input_port_action = action_for_port(port_id)->trigger;
  if (lf_tag_compare(intended_tag, input_port_action->last_known_status_tag) > 0) {
    LF_PRINT_DEBUG("Updating the last known status tag of port %d from " PRINTF_TAG " to " PRINTF_TAG ".", port_id,
                   input_port_action->last_known_status_tag.time - lf_time_start(),
                   input_port_action->last_known_status_tag.microstep, intended_tag.time - lf_time_start(),
                   intended_tag.microstep);
    input_port_action->last_known_status_tag = intended_tag;
    if (lf_tag_compare(intended_tag, env->current_tag) == 0) {
      set_network_port_status(port_id, absent);
    }
    lf_update_max_level(_fed.last_TAG, _fed.is_last_TAG_provisional);
    lf_cond_broadcast(&lf_port_status_changed);
    // Could be blocked waiting for physical time to advance to the STA, so unblock that too.
    lf_cond_broadcast(&env->event_q_changed);
  }

#ifdef FEDERATED_DECENTRALIZED
  // If this federate is idle (no local event at the absent tag), it would never
  // execute that tag and therefore would never send its own port-absent messages.
  // In a zero-delay cycle that stalls the peer until STAA expires. Insert a dummy
  // event so time advances and port-absent reactions can run.
  if (lf_tag_compare(intended_tag, env->current_tag) > 0 && !lf_is_tag_after_stop_tag(env, intended_tag)) {
    LF_PRINT_DEBUG("Inserting dummy event at tag " PRINTF_TAG " to process port-absent.",
                   intended_tag.time - lf_time_start(), intended_tag.microstep);
    event_t* dummy = _lf_create_dummy_events(env, intended_tag);
    pqueue_tag_insert(env->event_q, (pqueue_tag_element_t*)dummy);
    lf_cond_broadcast(&env->event_q_changed);
  }
#endif

  LF_MUTEX_UNLOCK(&env->mutex);

  return 0;
}

/**
 * Handle an open-ended absent (@ref MSG_TYPE_PORT_IDLE) from a peer that has no
 * further local events. Forever-STAA inputs stop blocking on that port until this
 * federate sends to the peer or a tagged message arrives. Finite STAA keeps its
 * timeout and ignores the notice. A notice completed before our latest same-tag
 * send to that peer is stale and is ignored.
 */
static int handle_port_idle_message(net_abstraction_t net, int fed_id) {
  size_t bytes_to_read = sizeof(uint16_t) + sizeof(uint16_t) + sizeof(instant_t) + sizeof(microstep_t);
  unsigned char buffer[bytes_to_read];
  if (read_from_net_close_on_error(net, bytes_to_read, buffer)) {
    return -1;
  }

  unsigned short port_id = extract_uint16(buffer);
  tag_t completed = extract_tag(&(buffer[sizeof(uint16_t) + sizeof(uint16_t)]));

#ifdef FEDERATED_DECENTRALIZED
  if (fed_id < 0 || fed_id >= NUMBER_OF_FEDERATES) {
    return 0;
  }
  environment_t* env;
  _lf_get_environments(&env);
  LF_MUTEX_LOCK(&env->mutex);
  ensure_last_zero_delay_send_tags();

  lf_action_base_t* action = action_for_port(port_id);
  bool stale = lf_tag_compare(completed, last_zero_delay_send_tag[fed_id]) < 0;
  if (staa_of_input(action) == FOREVER && !stale) {
    LF_PRINT_LOG("Upstream federate %d is idle after tag " PRINTF_TAG " on port %hu.", fed_id,
                 completed.time - lf_time_start(), completed.microstep, port_id);
    action->trigger->upstream_idle = true;
    if (lf_tag_compare(env->current_tag, action->trigger->last_known_status_tag) > 0 &&
        action->trigger->status == unknown) {
      action->trigger->status = absent;
    }
    lf_update_max_level(_fed.last_TAG, _fed.is_last_TAG_provisional);
    lf_cond_broadcast(&lf_port_status_changed);
    lf_cond_broadcast(&env->event_q_changed);
  } else {
    LF_PRINT_DEBUG("Ignoring idle notice from federate %d for port %hu.", fed_id, port_id);
  }
  LF_MUTEX_UNLOCK(&env->mutex);
#else
  (void)port_id;
  (void)completed;
  (void)fed_id;
#endif // FEDERATED_DECENTRALIZED
  return 0;
}

/**
 * Thread that listens for inputs from other federates.
 * This thread listens for messages of type MSG_TYPE_P2P_MESSAGE,
 * MSG_TYPE_P2P_TAGGED_MESSAGE, or MSG_TYPE_PORT_ABSENT (@see net_common.h) from the specified
 * peer federate and calls the appropriate handling function for
 * each message type. If an error occurs or an EOF is received
 * from the peer, then this procedure sets the corresponding
 * network abstraction in _fed.net_for_inbound_p2p_connections
 * to -1 and returns, terminating the thread.
 * @param _args The remote federate ID (cast to void*).
 *  This procedure frees the memory pointed to before returning.
 */
static void* listen_to_federates(void* _args) {
  initialize_lf_thread_id();
  uint16_t fed_id = (uint16_t)(uintptr_t)_args;

  LF_PRINT_LOG("Listening to federate %d.", fed_id);

  net_abstraction_t net = _fed.net_for_inbound_p2p_connections[fed_id];

  // Buffer for incoming messages.
  // This does not constrain the message size
  // because the message will be put into malloc'd memory.
  unsigned char buffer[FED_COM_BUFFER_SIZE];

  // Listen for messages from the federate.
  while (!_lf_termination_executed) {
    bool net_closed = false;
    // Read one byte to get the message type.
    LF_PRINT_DEBUG("Waiting for a P2P message.");
    bool bad_message = false;
    if (read_from_net_close_on_error(net, 1, buffer)) {
      // network abstraction has been closed.
      lf_print_info("network abstraction from federate %d is closed.", fed_id);
      // Stop listening to this federate.
      net_closed = true;
    } else {
      LF_PRINT_DEBUG("Received a P2P message of type %d.", buffer[0]);
      switch (buffer[0]) {
      case MSG_TYPE_P2P_MESSAGE:
        LF_PRINT_LOG("Received untimed message from federate %d.", fed_id);
        if (handle_message(net, fed_id)) {
          // Failed to complete the reading of a message on a physical connection.
          lf_print_warning("Failed to complete reading of message on physical connection.");
          net_closed = true;
        }
        break;
      case MSG_TYPE_P2P_TAGGED_MESSAGE:
        LF_PRINT_LOG("Received tagged message from federate %d.", fed_id);
        if (handle_tagged_message(net, fed_id)) {
          // P2P tagged messages are only used in decentralized coordination, and
          // it is not a fatal error if the network abstraction is closed before the whole message is read.
          // But this thread should exit.
          lf_print_warning("Failed to complete reading of tagged message.");
          net_closed = true;
        }
        break;
      case MSG_TYPE_PORT_ABSENT:
        LF_PRINT_LOG("Received port absent message from federate %d.", fed_id);
        if (handle_port_absent_message(net, fed_id)) {
          // P2P tagged messages are only used in decentralized coordination, and
          // it is not a fatal error if the network abstraction is closed before the whole message is read.
          // But this thread should exit.
          lf_print_warning("Failed to complete reading of tagged message.");
          net_closed = true;
        }
        break;
      case MSG_TYPE_PORT_IDLE:
        LF_PRINT_LOG("Received port idle notice from federate %d.", fed_id);
        if (handle_port_idle_message(net, fed_id)) {
          // P2P tagged messages are only used in decentralized coordination, and
          // it is not a fatal error if the network abstraction is closed before the whole message is read.
          // But this thread should exit.
          lf_print_warning("Failed to complete reading of tagged message.");
          net_closed = true;
        }
        break;
      default:
        bad_message = true;
      }
    }
    if (bad_message) {
      lf_print_error("Received erroneous message type: %d. Closing the network abstraction.", buffer[0]);
      // Trace the event when tracing is enabled
      tracepoint_federate_from_federate(receive_UNIDENTIFIED, _lf_my_fed_id, fed_id, NULL);
      break; // while loop
    }
    if (net_closed) {
      // For decentralized execution, once this network abstraction is closed, we
      // update last known tags of all ports connected to the specified federate,
      // which would eliminate the need to wait for STAA to assume an input is absent.
      _fed.upstream_fed_is_connected[fed_id] = false;
      mark_inputs_known_absent(fed_id);

      break; // while loop
    }
  }
  return NULL;
}

/**
 * Close the network abstraction that sends outgoing messages to the
 * specified federate ID. This function acquires the lf_outbound_net_mutex mutex lock
 * if _lf_normal_termination is true and otherwise proceeds without the lock.
 * @param fed_id The ID of the peer federate receiving messages from this
 *  federate, or -1 if the RTI (centralized coordination).
 */
static void close_outbound_net(int fed_id) {
  assert(fed_id >= 0 && fed_id < NUMBER_OF_FEDERATES);
  // Close outbound connections, in case they have not closed themselves.
  // This will result in EOF being sent to the remote federate, except for
  // abnormal termination, in which case it will just close the network abstraction.
  if (_lf_normal_termination) {
    LF_MUTEX_LOCK(&lf_outbound_net_mutex);
    if (_fed.net_for_outbound_p2p_connections[fed_id] != NULL) {
      // Close the network abstraction by sending a FIN packet indicating that no further writes
      // are expected.  Then read until we get an EOF indication.
      shutdown_net(_fed.net_for_outbound_p2p_connections[fed_id], true);
      _fed.net_for_outbound_p2p_connections[fed_id] = NULL;
    }
    LF_MUTEX_UNLOCK(&lf_outbound_net_mutex);
  } else {
    shutdown_net(_fed.net_for_outbound_p2p_connections[fed_id], false);
    _fed.net_for_outbound_p2p_connections[fed_id] = NULL;
  }
}

#ifdef FEDERATED_AUTHENTICATED
/**
 * Perform HMAC-based authentication with the RTI, using the federation ID
 * as an HMAC key.
 * @return 0 for success, -1 for failure.
 */
static int perform_hmac_authentication() {

  // Send buffer including message type, federate ID, federate's nonce.
  size_t fed_id_length = sizeof(uint16_t);
  size_t message_length = 1 + fed_id_length + NONCE_LENGTH;
  unsigned char fed_hello_buf[message_length];
  fed_hello_buf[0] = MSG_TYPE_FED_NONCE;
  encode_uint16((uint16_t)_lf_my_fed_id, &fed_hello_buf[1]);
  unsigned char fed_nonce[NONCE_LENGTH];
  RAND_bytes(fed_nonce, NONCE_LENGTH);
  memcpy(&fed_hello_buf[1 + fed_id_length], fed_nonce, NONCE_LENGTH);

  // No mutex needed during startup, hence the NULL argument.
  write_to_net_fail_on_error(_fed.net_to_RTI, message_length, fed_hello_buf, NULL, "Failed to write nonce.");

  // Check HMAC of received FED_RESPONSE message.
  unsigned int hmac_length = SHA256_HMAC_LENGTH;
  size_t federation_id_length = strnlen(federation_metadata.federation_id, 255);

  unsigned char received[1 + NONCE_LENGTH + hmac_length];
  if (read_from_net_close_on_error(_fed.net_to_RTI, 1 + NONCE_LENGTH + hmac_length, received)) {
    lf_print_warning("Failed to read RTI response.");
    return -1;
  }
  if (received[0] != MSG_TYPE_RTI_RESPONSE) {
    if (received[0] == MSG_TYPE_FAILED) {
      lf_print_error("RTI has failed.");
      return -1;
    } else if (received[0] == MSG_TYPE_REJECT && received[1] == (unsigned char)RTI_NOT_EXECUTED_WITH_AUTH) {
      lf_print_error("RTI is not executed with HMAC option.");
      return -1;
    } else {
      lf_print_error("Received unexpected response %u from the RTI (see net_common.h).", received[0]);
      return -1;
    }
  }
  // Create tag to compare to received tag.
  unsigned char buf_to_check[1 + fed_id_length + NONCE_LENGTH];
  buf_to_check[0] = MSG_TYPE_RTI_RESPONSE;
  encode_uint16((uint16_t)_lf_my_fed_id, &buf_to_check[1]);
  memcpy(&buf_to_check[1 + fed_id_length], fed_nonce, NONCE_LENGTH);
  unsigned char fed_tag[hmac_length];
  HMAC(EVP_sha256(), federation_metadata.federation_id, federation_id_length, buf_to_check,
       1 + fed_id_length + NONCE_LENGTH, fed_tag, &hmac_length);

  // Compare received tag and created tag.
  if (memcmp(&received[1 + NONCE_LENGTH], fed_tag, hmac_length) != 0) {
    // HMAC does not match. Send back a MSG_TYPE_REJECT message.
    lf_print_error("HMAC authentication failed.");
    unsigned char response[2];
    response[0] = MSG_TYPE_REJECT;
    response[1] = (unsigned char)HMAC_DOES_NOT_MATCH;

    // Ignore errors on writing back.
    write_to_net(_fed.net_to_RTI, 2, response);
    return -1;
  } else {
    LF_PRINT_LOG("HMAC verified.");
    // HMAC tag is created with MSG_TYPE_FED_RESPONSE and received federate nonce.
    unsigned char mac_buf[1 + NONCE_LENGTH];
    mac_buf[0] = MSG_TYPE_FED_RESPONSE;
    memcpy(&mac_buf[1], &received[1], NONCE_LENGTH);
    // Buffer for message type and HMAC tag.
    unsigned char sender[1 + hmac_length];
    sender[0] = MSG_TYPE_FED_RESPONSE;
    HMAC(EVP_sha256(), federation_metadata.federation_id, federation_id_length, mac_buf, 1 + NONCE_LENGTH, &sender[1],
         &hmac_length);

    write_to_net_fail_on_error(_fed.net_to_RTI, 1 + hmac_length, sender, NULL, "Failed to write fed response.");
  }
  return 0;
}
#endif

/**
 * @brief Handle message from the RTI that an upstream federate has connected.
 *
 */
static void handle_upstream_connected_message(void) {
  size_t bytes_to_read = sizeof(uint16_t);
  unsigned char buffer[bytes_to_read];
  read_from_net_fail_on_error(_fed.net_to_RTI, bytes_to_read, buffer,
                              "Failed to read upstream connected message from RTI.");
  uint16_t connected = extract_uint16(buffer);
  tracepoint_federate_from_rti(receive_UPSTREAM_CONNECTED, _lf_my_fed_id, NULL);
  LF_PRINT_DEBUG("Received notification that upstream federate %d has connected", connected);
  // Mark the upstream as connected.
  for (size_t i = 0; i < _lf_zero_delay_cycle_action_table_size; i++) {
    if (_lf_zero_delay_cycle_upstream_ids[i] == connected) {
      _lf_zero_delay_cycle_upstream_disconnected[i] = false;
    }
  }
}

/**
 * @brief Handle message from the RTI that an upstream federate has disconnected.
 *
 */
static void handle_upstream_disconnected_message(void) {
  size_t bytes_to_read = sizeof(uint16_t);
  unsigned char buffer[bytes_to_read];
  read_from_net_fail_on_error(_fed.net_to_RTI, bytes_to_read, buffer,
                              "Failed to read upstream disconnected message from RTI.");
  uint16_t disconnected = extract_uint16(buffer);
  tracepoint_federate_from_rti(receive_UPSTREAM_DISCONNECTED, _lf_my_fed_id, NULL);
  LF_PRINT_DEBUG("Received notification that upstream federate %d has disconnected", disconnected);
  // Mark the upstream as disconnected.
  for (size_t i = 0; i < _lf_zero_delay_cycle_action_table_size; i++) {
    if (_lf_zero_delay_cycle_upstream_ids[i] == disconnected) {
      _lf_zero_delay_cycle_upstream_disconnected[i] = true;
    }
  }
}

/**
 * @brief Handle a message from the RTI that a transient downstream federate has connected.
 *
 * This function reads the downstream federate's ID, together with the its effective start tag,
 * port and IP address. Then it establishes (or re-establishes) the P2P connection to it.
 */
static void handle_downstream_connected_message(void) {
  size_t bytes_to_read = MSG_TYPE_DOWNSTREAM_CONNECTED_LENGTH - 1;
  unsigned char buffer[bytes_to_read];
  read_from_net_fail_on_error(_fed.net_to_RTI, bytes_to_read, buffer, NULL,
                              "Failed to read downstream connected message from RTI.");
  uint16_t remote_federate_id = extract_uint16(buffer);
  tracepoint_federate_from_rti(receive_DOWNSTREAM_CONNECTED, _lf_my_fed_id, NULL);
  LF_PRINT_DEBUG("Received notification that downstream transient federate %d has connected.", remote_federate_id);

  // Get the effective start tag to be recorded in lf_connect_to_federate() after acquiring the lock.
  tag_t joined_tag = extract_tag(&buffer[2]);

  // Read the port number and IP address
  int32_t server_port = extract_int32(&buffer[2 + 12]);
  uint32_t ip_address = extract_uint32(&buffer[2 + 12 + 4]);

  lf_connect_to_federate(remote_federate_id, joined_tag, server_port, ip_address);
}

/**
 * @brief Handle message from the RTI that a transient downstream federate has disconnected.
 *
 * Reads the downstream federate's ID and closes the outbound P2P net to it.
 */
static void handle_downstream_disconnected_message(void) {
  size_t bytes_to_read = sizeof(uint16_t);
  unsigned char buffer[bytes_to_read];
  read_from_net_fail_on_error(_fed.net_to_RTI, bytes_to_read, buffer, NULL,
                              "Failed to read downstream disconnected message from RTI.");
  uint16_t remote_federate_id = extract_uint16(buffer);
  tracepoint_federate_from_rti(receive_DOWNSTREAM_DISCONNECTED, _lf_my_fed_id, NULL);
  LF_PRINT_DEBUG("Received notification that downstream transient federate %d has disconnected.", remote_federate_id);

  LF_MUTEX_LOCK(&lf_outbound_net_mutex);
  net_abstraction_t net = _fed.net_for_outbound_p2p_connections[remote_federate_id];
  _fed.net_for_outbound_p2p_connections[remote_federate_id] = NULL;
  LF_MUTEX_UNLOCK(&lf_outbound_net_mutex);
  if (net != NULL) {
    shutdown_net(net, false);
  }
}

/**
 * Send the specified tag to the RTI and wait for a response.
 * The timestamp in the specified tag should be current physical time of the
 * federate, and the response will be the designated start time for
 * the federate. See net_common.h for more details.
 *
 * This procedure blocks until the response is
 * received from the RTI.
 * @param suggested_start_tag The suggested start tag by the federate.
 * @return The designated start time for the federate.
 */
static instant_t get_start_time_from_rti(tag_t suggested_start_tag) {
  if (!_fed.is_transient) {
    send_time(suggested_start_tag.time);
  } else {
#ifdef FEDERATED_DECENTRALIZED
    send_tag(MSG_TYPE_TAG, suggested_start_tag, true);
#else
    send_time(suggested_start_tag.time);
#endif
  }

  // Read bytes from the network abstraction. We need 9 bytes.
  // Buffer for message ID plus timestamp.
  size_t buffer_length = (_fed.is_transient) ? MSG_TYPE_TIMESTAMP_TAG_LENGTH : MSG_TYPE_TIMESTAMP_LENGTH;
  unsigned char buffer[buffer_length];

  uint16_t pending_downstream_ids[_fed.number_of_downstream_p2p_transients > 0
                                      ? _fed.number_of_downstream_p2p_transients
                                      : 1];
  size_t num_pending_downstream = 0;

  while (true) {
    read_from_net_fail_on_error(_fed.net_to_RTI, 1, buffer, "Failed to read MSG_TYPE_TIMESTAMP message from RTI.");
    // First byte received is the message ID.
    if (buffer[0] != MSG_TYPE_TIMESTAMP) {
      if (buffer[0] == MSG_TYPE_FAILED) {
        lf_print_error_and_exit("RTI has failed.");
      } else if (buffer[0] == MSG_TYPE_UPSTREAM_CONNECTED) {
        // We need to handle this message and continue waiting for MSG_TYPE_TIMESTAMP to arrive
        handle_upstream_connected_message();
        continue;
      } else if (buffer[0] == MSG_TYPE_UPSTREAM_DISCONNECTED) {
        // We need to handle this message and continue waiting for MSG_TYPE_TIMESTAMP to arrive
        handle_upstream_disconnected_message();
        continue;
      } else if (buffer[0] == MSG_TYPE_DOWNSTREAM_DISCONNECTED) {
        // A transient downstream federate disconnected before we even got our start time.
        // Drain the federate ID payload and continue waiting for MSG_TYPE_TIMESTAMP.
        handle_downstream_disconnected_message();
        continue;
      } else if (buffer[0] == MSG_TYPE_DOWNSTREAM_CONNECTED) {
        // Defer lf_connect_to_federate() until after MSG_TYPE_TIMESTAMP is received.
        // Read the federate ID payload now to drain the net_abs, but do not attempt the
        // address query yet: the RTI may have written MSG_TYPE_TIMESTAMP into this net_abs
        // right after MSG_TYPE_DOWNSTREAM_CONNECTED (from send_start_tag_locked running
        // concurrently for the joining transient), so any read inside lf_connect_to_federate
        // would consume those bytes and crash with "Unexpected reply of type 2".
        // Drain the start_tag, as well as the port and IP address
        unsigned char oc_buf[MSG_TYPE_DOWNSTREAM_CONNECTED_LENGTH - 1];
        read_from_net_fail_on_error(_fed.net_to_RTI, MSG_TYPE_DOWNSTREAM_CONNECTED_LENGTH - 1, oc_buf, NULL,
                                    "Failed to read downstream connected federate ID.");
        tracepoint_federate_from_rti(receive_DOWNSTREAM_CONNECTED, _lf_my_fed_id, NULL);
        uint16_t remote_federate_id = extract_uint16(oc_buf);
        LF_PRINT_DEBUG("Deferring P2P connection to downstream transient federate %d until after "
                       "start time is received.",
                       remote_federate_id);
        if (num_pending_downstream < _fed.number_of_downstream_p2p_transients) {
          pending_downstream_ids[num_pending_downstream++] = remote_federate_id;
        }
        // We do not save the remaining information
        continue;
      } else {
        lf_print_error_and_exit("Expected a MSG_TYPE_TIMESTAMP message from the RTI. Got %u (see net_common.h).",
                                buffer[0]);
      }
    } else {
      read_from_net_fail_on_error(_fed.net_to_RTI, buffer_length - 1, buffer + 1,
                                  "Failed to read MSG_TYPE_TIMESTAMP message from RTI.");
      break;
    }
  }

  LF_PRINT_DEBUG("Read %zu bytes.", buffer_length);

  instant_t timestamp = extract_int64(&(buffer[1]));
  lf_print_info("Federation start time is: " PRINTF_TIME ".", timestamp);
  if (_fed.is_transient) {
    effective_start_tag = extract_tag(&(buffer[9]));
    lf_print_info("Effective relative start tag is: " PRINTF_TAG ".", effective_start_tag.time - timestamp,
                  effective_start_tag.microstep);
  } else {
    effective_start_tag = (tag_t){.time = timestamp, .microstep = 0u};
  }

  // Trace the event when tracing is enabled.
  // Note that we report in the trace the effective_start_tag.
  // This is rather a choice. To be changed, if needed, of course.
  tracepoint_federate_from_rti(receive_TIMESTAMP, _lf_my_fed_id, &effective_start_tag);
  LF_PRINT_LOG("Current physical time is: " PRINTF_TIME ".", lf_time_physical());

  // Now that MSG_TYPE_TIMESTAMP has been received and the start time is known, it is safe
  // to establish outbound P2P connections to any transient downstream federates that sent
  // DOWNSTREAM_CONNECTED notifications while we were waiting. The ADDRESS_QUERY round-trip
  // can proceed without risk of consuming queued TIMESTAMP bytes.
  for (size_t i = 0; i < num_pending_downstream; i++) {
    LF_PRINT_DEBUG("Establishing deferred P2P connection to downstream transient federate %d.",
                   pending_downstream_ids[i]);
    lf_connect_to_federate(pending_downstream_ids[i], effective_start_tag, -1, 0);
  }

  return timestamp;
}

/**
 * Handle a time advance grant (TAG) message from the RTI.
 * This updates the last known status tag for each network input
 * port, and broadcasts a signal, which may cause a blocking
 * port absent reaction to unblock.
 *
 * In addition, this updates the last known TAG/PTAG and broadcasts
 * a notification of this update, which may unblock whichever worker
 * thread is trying to advance time.
 *
 * @note This function is very similar to handle_provisional_tag_advance_grant() except that
 *  it sets last_TAG_was_provisional to false.
 */
static void handle_tag_advance_grant(void) {
  // Environment is always the one corresponding to the top-level scheduling enclave.
  environment_t* env;
  _lf_get_environments(&env);

  size_t bytes_to_read = sizeof(instant_t) + sizeof(microstep_t);
  unsigned char buffer[bytes_to_read];
  read_from_net_fail_on_error(_fed.net_to_RTI, bytes_to_read, buffer, "Failed to read tag advance grant from RTI.");
  tag_t TAG = extract_tag(buffer);

  // Trace the event when tracing is enabled
  tracepoint_federate_from_rti(receive_TAG, _lf_my_fed_id, &TAG);

  LF_MUTEX_LOCK(&env->mutex);

  // Update the last known status tag of all network input ports
  // to the TAG received from the RTI. Here we assume that the RTI
  // knows the status of network ports up to and including the granted tag,
  // so by extension, we assume that the federate can safely rely
  // on the RTI to handle port statuses up until the granted tag.
  update_last_known_status_on_input_ports(TAG, env);

  // It is possible for this federate to have received a PTAG
  // earlier with the same tag as this TAG.
  if (lf_tag_compare(TAG, _fed.last_TAG) >= 0) {
    _fed.last_TAG = TAG;
    _fed.is_last_TAG_provisional = false;
    LF_PRINT_LOG("Received Time Advance Grant (TAG): " PRINTF_TAG ".", _fed.last_TAG.time - start_time,
                 _fed.last_TAG.microstep);
  } else {
    LF_MUTEX_UNLOCK(&env->mutex);
    lf_print_error("Received a TAG " PRINTF_TAG " that wasn't larger "
                   "than the previous TAG or PTAG " PRINTF_TAG ". Ignoring the TAG.",
                   TAG.time - start_time, TAG.microstep, _fed.last_TAG.time - start_time, _fed.last_TAG.microstep);
    return;
  }
  // Notify everything that is blocked.
  lf_cond_broadcast(&env->event_q_changed);

  LF_MUTEX_UNLOCK(&env->mutex);
}

#ifdef FEDERATED_DECENTRALIZED
/**
 * @brief Return true if there is an input port among those with a given STAA whose status is
 * unknown.
 *
 * @param staa_elem A record of all input port actions.
 */
static bool a_port_is_unknown(staa_t* staa_elem) {
  bool do_wait = false;
  for (size_t j = 0; j < staa_elem->num_actions; ++j) {
    if (staa_elem->actions[j]->trigger->status == unknown) {
      do_wait = true;
      break;
    }
  }
  return do_wait;
}

/**
 * @brief Return the port ID of the port associated with the given action.
 * @return The port ID or -1 if there is no match.
 */
static int id_of_action(lf_action_base_t* input_port_action) {
  for (size_t i = 0; i < _lf_action_table_size; i++) {
    if (_lf_action_table[i] == input_port_action)
      return i;
  }
  return -1;
}

#endif

#ifdef FEDERATED_DECENTRALIZED
/**
 * @brief Return true if all network input ports are known up to the specified tag.
 *
 * Ports from a currently-disconnected transient upstream are skipped: they are
 * considered permanently absent while disconnected and must not block advancement.
 * Used by lf_wait_until_time to decide whether to add the STA offset before
 * advancing to the next tag.
 *
 * @param tag The tag up to which all ports must be known.
 * @return true if every eligible port has last_known_status_tag >= tag.
 */
static bool inputs_known_to(tag_t tag) {
  for (size_t i = 0; i < _lf_action_table_size; i++) {
    int src = _lf_action_table[i]->source_id;
    if (src >= 0 && _fed.upstream_fed_is_transient[src] && !_fed.upstream_fed_is_connected[src])
      continue; // absent transient: known to be absent for all time
    tag_t known_to = _lf_action_table[i]->trigger->last_known_status_tag;
    if (lf_tag_compare(known_to, tag) < 0)
      return false;
  }
  return true;
}
#endif // FEDERATED_DECENTRALIZED

/**
 * @brief Thread handling setting the known absent status of input ports.
 *
 * For the code-generated array of STAA offsets `staa_lst`, which is sorted by STAA offset,
 * wait for physical time to advance to the current time plus the STAA offset,
 * then set the absent status of the input ports associated with the STAA.
 * Then wait for current time to advance and start over.
 */
#ifdef FEDERATED_DECENTRALIZED
static void* update_ports_from_staa_offsets(void* args) {
  (void)args;
  initialize_lf_thread_id();
  if (staa_lst_size == 0)
    return NULL; // Nothing to do.
  // NOTE: Using only the top-level environment, which is the one that deals with network
  // input ports.
  environment_t* env;
  _lf_get_environments(&env);
  LF_MUTEX_LOCK(&env->mutex);
  while (!_lf_termination_executed) {
    LF_PRINT_DEBUG("**** (update thread) starting");
    tag_t tag_when_started_waiting = lf_tag(env);
    for (size_t i = 0; i < staa_lst_size; ++i) {
      staa_t* staa_elem = staa_lst[i];
      // The staa_elem is adjusted in the code generator to have subtracted the delay on the
      // connection. The list is sorted in increasing order of adjusted STAA offsets. We need to add
      // the lf_fed_STA_offset to the wait time and guard against overflow. Skip this if the current
      // tag is the dynamically determined stop time (due to a call to lf_request_stop()).  This is
      // indicated by a stop_tag with microstep greater than 0.
      interval_t wait_time = 0;
      if (lf_tag_compare(env->current_tag, env->stop_tag) != 0 || env->stop_tag.microstep == 0) {
        wait_time = lf_time_add(staa_elem->STAA, lf_fed_STA_offset);
      }
      instant_t wait_until_time = lf_time_add(env->current_tag.time, wait_time);
      LF_PRINT_DEBUG("**** (update thread) wait_until_time: " PRINTF_TIME, wait_until_time - lf_time_start());

      // The wait_until call will release the env->mutex while it is waiting.
      // However, it will not release the env->mutex if the wait time is too small.
      // At the cost of a small additional delay in deciding a port is absent,
      // we require a minimum wait time here.  Note that zero-valued STAAs are
      // included, and STA might be zero or very small.
      // In this case, this thread will fail to ever release the environment mutex.
      // This causes chaos.  The MIN_SLEEP_DURATION is the smallest amount of time
      // that wait_until will actually wait. Note that this strategy does not
      // block progress of any execution that is actually processing events.
      // It only slightly delays the decision that an event is absent, and only
      // if the STAA and STA are extremely small.
      if (wait_time < 5 * MIN_SLEEP_DURATION) {
        wait_until_time += 5 * MIN_SLEEP_DURATION;
      }
      // Before waiting, immediately resolve ports whose upstream transient is absent.
      // These do not need to wait for the STAA timeout.
      for (size_t j = 0; j < staa_elem->num_actions; ++j) {
        lf_action_base_t* input_port_action = staa_elem->actions[j];
        int src = input_port_action->source_id;

        bool upstream_is_absent_transient = _fed.upstream_fed_is_transient[src] && !_fed.upstream_fed_is_connected[src];
        if (upstream_is_absent_transient) { //} && input_port_action->trigger->status == unknown) {
          input_port_action->trigger->status = absent;
          LF_PRINT_DEBUG("**** (update thread) Transient absent, marking port absent at tag " PRINTF_TAG,
                         lf_tag(env).time - start_time, lf_tag(env).microstep);
          update_last_known_status_on_input_port(env, lf_tag(env), id_of_action(input_port_action), false);
          lf_cond_broadcast(&lf_port_status_changed);
        }
      }
      while (!_lf_termination_executed && a_port_is_unknown(staa_elem)) {
        LF_PRINT_DEBUG("**** (update thread) waiting until: " PRINTF_TIME, wait_until_time - lf_time_start());
        if (wait_until(wait_until_time, &lf_port_status_changed)) {
          // Specified timeout time was reached.
          // If the current tag has changed, start over.
          if (lf_tag_compare(lf_tag(env), tag_when_started_waiting) != 0) {
            break;
          }
          /* Possibly useful for debugging:
          tag_t current_tag = lf_tag(env);
          LF_PRINT_DEBUG("**** (update thread) Assuming absent! " PRINTF_TAG, current_tag.time -
          lf_time_start(), current_tag.microstep); LF_PRINT_DEBUG("**** (update thread) Lag is "
          PRINTF_TIME, current_tag.time - lf_time_physical()); LF_PRINT_DEBUG("**** (update thread)
          Wait until time is " PRINTF_TIME, wait_until_time - lf_time_start());
          */

          // Mark input ports absent.
          for (size_t j = 0; j < staa_elem->num_actions; ++j) {
            lf_action_base_t* input_port_action = staa_elem->actions[j];
            if (input_port_action->trigger->status == unknown) {
              input_port_action->trigger->status = absent;
              LF_PRINT_DEBUG("**** (update thread) Assuming port absent at tag " PRINTF_TAG,
                             lf_tag(env).time - start_time, lf_tag(env).microstep);
              update_last_known_status_on_input_port(env, lf_tag(env), id_of_action(input_port_action), false);
              lf_cond_broadcast(&lf_port_status_changed);
            }
          }
        }
        // If the tag has advanced, start over.
        if (lf_tag_compare(lf_tag(env), tag_when_started_waiting) != 0)
          break;
      }
      // If the tag has advanced, start over.
      if (_lf_termination_executed || lf_tag_compare(lf_tag(env), tag_when_started_waiting) != 0)
        break;
    }
    // If the tag has advanced, start over.
    if (_lf_termination_executed || lf_tag_compare(lf_tag(env), tag_when_started_waiting) != 0)
      continue;

    // At this point, the current tag is the same as when we started waiting
    // and all ports should be known, and hence max_level_allowed_to_advance
    // should be INT_MAX.  Check this to prevent an infinite wait.
    if (max_level_allowed_to_advance != INT_MAX) {
      // If this occurs, then the current tag advanced during a wait.
      // Some ports may have been reset to uknown during that wait, in which case,
      // it would be huge mistake to enter the wait for a new tag below because the
      // program will freeze.  First, check whether any ports are unknown:
      bool port_unknown = false;
      for (size_t i = 0; i < staa_lst_size; ++i) {
        staa_t* staa_elem = staa_lst[i];
        if (a_port_is_unknown(staa_elem)) {
          port_unknown = true;
          break;
        }
      }
      if (!port_unknown) {
        // If this occurs, then there is a race condition that can lead to deadlocks.
        lf_print_error_and_exit("**** (update thread) Inconsistency: All ports are known, but MLAA is blocking.");
      }

      // Since max_level_allowed_to_advance will block advancement of time, we cannot follow
      // through to the next step without deadlocking.  Wait some time, then continue.
      // The wait is necessary to prevent a busy wait, which will only occur if port
      // status are always known inside the while loop
      // Be sure to use wait_until() instead of sleep() because sleep() will not release the mutex.
      instant_t wait_until_time = lf_time_add(env->current_tag.time, 2 * MIN_SLEEP_DURATION);
      wait_until(wait_until_time, &lf_port_status_changed);

      continue;
    }

    // Wait until we progress to a new tag.
    while (lf_tag_compare(lf_tag(env), tag_when_started_waiting) == 0) {
      // The following will release the env->mutex while waiting.
      LF_PRINT_DEBUG("**** (update thread) Waiting for tags to not match: " PRINTF_TAG ", " PRINTF_TAG,
                     lf_tag(env).time - lf_time_start(), lf_tag(env).microstep,
                     tag_when_started_waiting.time - lf_time_start(), tag_when_started_waiting.microstep);
      // Ports are reset to unknown at the start of new tag, so that will wake this up.
      lf_cond_wait(&lf_port_status_changed);
    }
    LF_PRINT_DEBUG("**** (update thread) Tags after wait: " PRINTF_TAG ", and before: " PRINTF_TAG,
                   lf_tag(env).time - lf_time_start(), lf_tag(env).microstep,
                   tag_when_started_waiting.time - lf_time_start(), tag_when_started_waiting.microstep);
  }
  LF_MUTEX_UNLOCK(&env->mutex);
  return NULL;
}
#endif // FEDERATED_DECENTRALIZED

/**
 * Handle a provisional tag advance grant (PTAG) message from the RTI.
 * This updates the last known TAG/PTAG and broadcasts
 * a notification of this update, which may unblock whichever worker
 * thread is trying to advance time.
 * If current_time is less than the specified PTAG, then this will
 * also insert into the event_q a dummy event with the specified tag.
 * This will ensure that the federate advances time to the specified
 * tag and, for centralized coordination, stimulates null-message-sending
 * output reactions at that tag.
 *
 * @note This function is similar to handle_tag_advance_grant() except that
 *  it sets last_TAG_was_provisional to true and also it does not update the
 *  last known tag for input ports unless there is an upstream federate that is
 *  disconnected.
 */
static void handle_provisional_tag_advance_grant() {
  // Environment is always the one corresponding to the top-level scheduling enclave.
  environment_t* env;
  _lf_get_environments(&env);

  size_t bytes_to_read = sizeof(instant_t) + sizeof(microstep_t);
  unsigned char buffer[bytes_to_read];
  read_from_net_fail_on_error(_fed.net_to_RTI, bytes_to_read, buffer,
                              "Failed to read provisional tag advance grant from RTI.");
  tag_t PTAG = extract_tag(buffer);

  // Trace the event when tracing is enabled
  tracepoint_federate_from_rti(receive_PTAG, _lf_my_fed_id, &PTAG);

  // Note: it is important that last_known_status_tag of ports does not
  // get updated to a PTAG value because a PTAG does not indicate that
  // the RTI knows about the status of all ports up to and _including_
  // the value of PTAG. Only a TAG message indicates that.
  LF_MUTEX_LOCK(&env->mutex);

  // Sanity check
  if (lf_tag_compare(PTAG, _fed.last_TAG) < 0 ||
      (lf_tag_compare(PTAG, _fed.last_TAG) == 0 && !_fed.is_last_TAG_provisional)) {
    LF_MUTEX_UNLOCK(&env->mutex);
    lf_print_error_and_exit("Received a PTAG " PRINTF_TAG " that is equal or earlier "
                            "than an already received TAG " PRINTF_TAG ".",
                            PTAG.time, PTAG.microstep, _fed.last_TAG.time, _fed.last_TAG.microstep);
  }

  _fed.last_TAG = PTAG;
  _fed.is_last_TAG_provisional = true;
  LF_PRINT_LOG("At tag " PRINTF_TAG ", received Provisional Tag Advance Grant (PTAG): " PRINTF_TAG ".",
               env->current_tag.time - start_time, env->current_tag.microstep, _fed.last_TAG.time - start_time,
               _fed.last_TAG.microstep);

  for (size_t i = 0; i < _lf_zero_delay_cycle_action_table_size; i++) {
    if (_lf_zero_delay_cycle_upstream_disconnected[i]) {
      update_last_known_status_on_action(env, _lf_zero_delay_cycle_action_table[i], PTAG);
    }
  }

  // Even if we don't modify the event queue, we need to broadcast a change
  // because we do not need to continue to wait for a TAG.
  lf_cond_broadcast(&env->event_q_changed);
  // Notify level advance thread which is blocked.
  lf_update_max_level(_fed.last_TAG, _fed.is_last_TAG_provisional);
  lf_cond_broadcast(&lf_port_status_changed);

  // Possibly insert a dummy event into the event queue if current time is behind
  // (which it should be). Do not do this if the federate has not fully
  // started yet.

  if (lf_tag_compare(env->current_tag, PTAG) == 0) {
    // The current tag can equal the PTAG if we are at the start time
    // or if this federate has been able to advance time to the current
    // tag (e.g., it has no upstream federates). In either case, either
    // it is already treating the current tag as PTAG cycle (e.g. at the
    // start time) or it will be completing the current cycle and sending
    // a LTC message shortly. In either case, there is nothing more to do.
    LF_MUTEX_UNLOCK(&env->mutex);
    return;
  } else if (lf_tag_compare(env->current_tag, PTAG) > 0) {
    // Current tag is greater than the PTAG.
    // It could be that we have sent an LTC that crossed with the incoming
    // PTAG or that we have advanced to a tag greater than the PTAG.
    // In the former case, there is nothing more to do.
    // In the latter case, we may be blocked processing a PTAG cycle at
    // a greater tag or we may be in the middle of processing a regular
    // TAG. In either case, we know that at the PTAG tag, all outputs
    // have either been sent or are absent, so we can send an LTC.
    // Send an LTC to indicate absent outputs.
    lf_latest_tag_confirmed(PTAG);
    // Nothing more to do.
    LF_MUTEX_UNLOCK(&env->mutex);
    return;
  }
  // We now know env->current_tag < PTAG.

  if (PTAG.time != FOREVER) {
    // Schedule a dummy event at the specified tag.
    LF_PRINT_DEBUG("At tag " PRINTF_TAG ", inserting into the event queue a dummy event "
                   "with time " PRINTF_TIME " and microstep " PRINTF_MICROSTEP ".",
                   env->current_tag.time - start_time, env->current_tag.microstep, PTAG.time - start_time,
                   PTAG.microstep);
    // Dummy event points to a NULL trigger.
    event_t* dummy = _lf_create_dummy_events(env, PTAG);
    pqueue_tag_insert(env->event_q, (pqueue_tag_element_t*)dummy);
  }

  LF_MUTEX_UNLOCK(&env->mutex);
}

/**
 * Handle a MSG_TYPE_STOP_GRANTED message from the RTI.
 *
 * This function removes the global barrier on
 * logical time raised when lf_request_stop() was
 * called in the environment for each enclave.
 */
static void handle_stop_granted_message() {

  size_t bytes_to_read = MSG_TYPE_STOP_GRANTED_LENGTH - 1;
  unsigned char buffer[bytes_to_read];
  read_from_net_fail_on_error(_fed.net_to_RTI, bytes_to_read, buffer, "Failed to read stop granted from RTI.");

  tag_t received_stop_tag = extract_tag(buffer);

  // Trace the event when tracing is enabled
  tracepoint_federate_from_rti(receive_STOP_GRN, _lf_my_fed_id, &received_stop_tag);

  LF_PRINT_LOG("Received from RTI a MSG_TYPE_STOP_GRANTED message with elapsed tag " PRINTF_TAG ".",
               received_stop_tag.time - start_time, received_stop_tag.microstep);

  environment_t* env;
  int num_environments = _lf_get_environments(&env);

  for (int i = 0; i < num_environments; i++) {
    LF_MUTEX_LOCK(&env[i].mutex);

    // Sanity check.
    if (lf_tag_compare(received_stop_tag, env[i].current_tag) <= 0) {
      lf_print_error("RTI granted a MSG_TYPE_STOP_GRANTED tag that is equal to or less than this "
                     "federate's current "
                     "tag " PRINTF_TAG ". "
                     "Stopping at the next microstep instead.",
                     env[i].current_tag.time - start_time, env[i].current_tag.microstep);
      received_stop_tag = env[i].current_tag;
      received_stop_tag.microstep++;
    }

    lf_set_stop_tag(&env[i], received_stop_tag);
    LF_PRINT_DEBUG("Setting the stop tag to " PRINTF_TAG ".", env[i].stop_tag.time - start_time,
                   env[i].stop_tag.microstep);

    if (env[i].barrier.requestors)
      _lf_decrement_tag_barrier_locked(&env[i]);
    lf_cond_broadcast(&env[i].event_q_changed);
    LF_MUTEX_UNLOCK(&env[i].mutex);
  }
}

/**
 * @brief Handle a MSG_TYPE_STOP message from the RTI.
 *
 * This function simply calls lf_stop().
 */
void handle_stop() {
  // Trace the event when tracing is enabled
  tracepoint_federate_from_rti(receive_STOP, _lf_my_fed_id, NULL);

  lf_print("Received from RTI a MSG_TYPE_STOP at physical time " PRINTF_TIME ".", lf_time_physical());

  lf_stop();
}

/**
 * Handle a MSG_TYPE_STOP_REQUEST message from the RTI.
 */
static void handle_stop_request_message() {
  size_t bytes_to_read = MSG_TYPE_STOP_REQUEST_LENGTH - 1;
  unsigned char buffer[bytes_to_read];
  read_from_net_fail_on_error(_fed.net_to_RTI, bytes_to_read, buffer, "Failed to read stop request from RTI.");
  tag_t tag_to_stop = extract_tag(buffer);

  // Trace the event when tracing is enabled
  tracepoint_federate_from_rti(receive_STOP_REQ, _lf_my_fed_id, &tag_to_stop);
  LF_PRINT_LOG("Received from RTI a MSG_TYPE_STOP_REQUEST signal with tag " PRINTF_TAG ".",
               tag_to_stop.time - start_time, tag_to_stop.microstep);

  extern lf_mutex_t global_mutex;
  extern bool lf_stop_requested;
  bool already_blocked = false;

  LF_MUTEX_LOCK(&global_mutex);
  if (lf_stop_requested) {
    LF_PRINT_LOG("Ignoring MSG_TYPE_STOP_REQUEST from RTI because lf_request_stop has been called locally.");
    already_blocked = true;
  }
  // Treat the stop request from the RTI as if a local stop request had been received.
  lf_stop_requested = true;
  LF_MUTEX_UNLOCK(&global_mutex);

  // If we have previously received from the RTI a stop request,
  // or we have previously sent a stop request to the RTI,
  // then we have already blocked tag advance in enclaves.
  // Do not do this twice. The record of whether the first has occurred
  // is guarded by the outbound network abstraction mutex.
  // The second is guarded by the global mutex.
  // Note that the RTI should not send stop requests more than once to federates.
  LF_MUTEX_LOCK(&lf_outbound_net_mutex);
  if (_fed.received_stop_request_from_rti) {
    LF_PRINT_LOG("Redundant MSG_TYPE_STOP_REQUEST from RTI. Ignoring it.");
    already_blocked = true;
  } else if (!already_blocked) {
    // Do this only if lf_request_stop has not been called because it will
    // prevent lf_request_stop from sending.
    _fed.received_stop_request_from_rti = true;
  }
  LF_MUTEX_UNLOCK(&lf_outbound_net_mutex);

  if (already_blocked) {
    // Either we have sent a stop request to the RTI ourselves,
    // or we have previously received a stop request from the RTI.
    // Nothing more to do. Tag advance is already blocked on enclaves.
    return;
  }

  // Iterate over the scheduling enclaves to find the maximum current tag
  // and adjust the tag_to_stop if any of those is greater than tag_to_stop.
  // If not done previously, block tag advance in the enclave.
  environment_t* env;
  int num_environments = _lf_get_environments(&env);
  for (int i = 0; i < num_environments; i++) {
    LF_MUTEX_LOCK(&env[i].mutex);
    if (lf_tag_compare(tag_to_stop, env[i].current_tag) <= 0) {
      // Can't stop at the requested tag. Make a counteroffer.
      tag_to_stop = env->current_tag;
      tag_to_stop.microstep++;
    }
    // Set a barrier to prevent the enclave from advancing past the so-far tag to stop.
    _lf_increment_tag_barrier_locked(&env[i], tag_to_stop);

    LF_MUTEX_UNLOCK(&env[i].mutex);
  }
  // Send the reply, which is the least tag at which we can stop.
  unsigned char outgoing_buffer[MSG_TYPE_STOP_REQUEST_REPLY_LENGTH];
  ENCODE_STOP_REQUEST_REPLY(outgoing_buffer, tag_to_stop.time, tag_to_stop.microstep);

  // Trace the event when tracing is enabled
  tracepoint_federate_to_rti(send_STOP_REQ_REP, _lf_my_fed_id, &tag_to_stop);

  // Send the current logical time to the RTI.
  LF_MUTEX_LOCK(&lf_outbound_net_mutex);
  if (lf_rti_has_failed()) {
    LF_MUTEX_UNLOCK(&lf_outbound_net_mutex);
    return;
  }
  int failed = write_to_net_close_on_error(_fed.net_to_RTI, MSG_TYPE_STOP_REQUEST_REPLY_LENGTH, outgoing_buffer);
  LF_MUTEX_UNLOCK(&lf_outbound_net_mutex);
  if (failed) {
    lf_print_error("Failed to send the answer to MSG_TYPE_STOP_REQUEST to RTI.");
    lf_atomic_bool_compare_and_swap(&_fed.rti_failed, 0, 1);
    return;
  }

  LF_PRINT_DEBUG("Sent MSG_TYPE_STOP_REQUEST_REPLY to RTI with tag " PRINTF_TAG, tag_to_stop.time,
                 tag_to_stop.microstep);
}

/**
 * Handle a downstream next event tag (DNET) message from the RTI.
 */
static void handle_downstream_next_event_tag() {
  size_t bytes_to_read = sizeof(instant_t) + sizeof(microstep_t);
  unsigned char buffer[bytes_to_read];
  read_from_net_fail_on_error(_fed.net_to_RTI, bytes_to_read, buffer,
                              "Failed to read downstream next event tag from RTI.");
  tag_t DNET = extract_tag(buffer);

  // Trace the event when tracing is enabled
  tracepoint_federate_from_rti(receive_DNET, _lf_my_fed_id, &DNET);

  LF_PRINT_LOG("Received Downstream Next Event Tag (DNET): " PRINTF_TAG ".", DNET.time - start_time, DNET.microstep);
  _fed.received_any_DNET = true;

  environment_t* env;
  _lf_get_environments(&env);
  if (lf_tag_compare(DNET, _fed.last_skipped_NET) < 0) {
    LF_PRINT_LOG("The incoming DNET " PRINTF_TAG " is earlier than the last skipped NET " PRINTF_TAG
                 ". Send the skipped NET",
                 DNET.time - start_time, DNET.microstep, _fed.last_skipped_NET.time, _fed.last_skipped_NET.microstep);
    send_tag(MSG_TYPE_NEXT_EVENT_TAG, _fed.last_skipped_NET, false);
    _fed.last_sent_NET = _fed.last_skipped_NET;
    _fed.last_skipped_NET = NEVER_TAG;
  }

  _fed.last_DNET = DNET;
}

/**
 * Send a resign signal to the RTI.
 */
static void send_resign_signal() {
  size_t bytes_to_write = 1;
  unsigned char buffer[bytes_to_write];
  buffer[0] = MSG_TYPE_RESIGN;
  LF_MUTEX_LOCK(&lf_outbound_net_mutex);
  // Set before writing so the RTI listener sees it when the RTI closes the connection in response.
  lf_atomic_bool_compare_and_swap(&_fed.resigned, 0, 1);
  int failed = write_to_net_close_on_error(_fed.net_to_RTI, bytes_to_write, &(buffer[0]));
  LF_MUTEX_UNLOCK(&lf_outbound_net_mutex);
  if (failed) {
    lf_print_error("Failed to send MSG_TYPE_RESIGN.");
    lf_atomic_bool_compare_and_swap(&_fed.rti_failed, 0, 1);
    return;
  }
  LF_PRINT_LOG("Sent resign signal to the RTI.");
}

/**
 * Send a failed signal to the RTI.
 */
static void send_failed_signal() {
  size_t bytes_to_write = 1;
  unsigned char buffer[bytes_to_write];
  buffer[0] = MSG_TYPE_FAILED;
  LF_MUTEX_LOCK(&lf_outbound_net_mutex);
  int failed = write_to_net_close_on_error(_fed.net_to_RTI, bytes_to_write, &(buffer[0]));
  LF_MUTEX_UNLOCK(&lf_outbound_net_mutex);
  if (failed) {
    lf_print_error("Failed to send MSG_TYPE_FAILED.");
    lf_atomic_bool_compare_and_swap(&_fed.rti_failed, 0, 1);
    return;
  }
  LF_PRINT_LOG("Sent failed signal to the RTI.");
}

/**
 * Record that the RTI connection is no longer usable and unblock this federate
 * so it can shut down.
 *
 * The RTI sends MSG_TYPE_FAILED only when it is forced to exit, for example
 * by SIGINT. This thread must not call exit(): termination() is an atexit
 * handler that joins this thread, and a concurrent exit() from the main
 * thread runs that handler twice. Instead, record the failure, unblock every
 * enclave, and return so the main thread can exit once.
 *
 * @param report_error Print "RTI has failed" when the RTI actually failed.
 * False after a normal EOF: that path has already logged
 * "Connection to the RTI closed with an EOF."
 */
static void handle_rti_failed_message(bool report_error) {
  if (report_error) {
    lf_print_error("RTI has failed. Shutting down federate.");
  }
  // Full barrier, so a later atomic load on the main thread sees this store.
  lf_atomic_bool_compare_and_swap(&_fed.rti_failed, 0, 1);

  environment_t* env;
  int num_env = _lf_get_environments(&env);
  for (int i = 0; i < num_env; i++) {
    LF_MUTEX_LOCK(&env[i].mutex);
    // last_TAG and lf_port_status_changed are guarded by the top-level environment mutex.
    // FOREVER_TAG covers every tag lf_send_next_event_tag might still be waiting on.
    // The RTI will not send another TAG. INT_MAX unblocks any level stall waiting
    // on a port status that will never arrive.
    if (i == 0) {
      _fed.last_TAG = FOREVER_TAG;
      _fed.is_last_TAG_provisional = false;
      max_level_allowed_to_advance = INT_MAX;
      lf_cond_broadcast(&lf_port_status_changed);
    }

    tag_t new_stop_tag;
    new_stop_tag.time = env[i].current_tag.time;
    new_stop_tag.microstep = env[i].current_tag.microstep + 1;
    lf_set_stop_tag(&env[i], new_stop_tag);

    // Let a thread blocked in _lf_wait_on_tag_barrier() reach the stop tag.
    // Leave requestors alone. handle_tagged_message() increments the count
    // before reading a payload and decrements it when that read finishes.
    // Consuming those counts here makes the later decrement negative, and
    // _lf_decrement_tag_barrier_locked() then calls exit() from that listener.
    if (env[i].barrier.requestors > 0) {
      env[i].barrier.horizon = FOREVER_TAG;
      lf_cond_broadcast(&env[i].global_tag_barrier_requestors_reached_zero);
    }
    lf_cond_broadcast(&env[i].event_q_changed);
    LF_MUTEX_UNLOCK(&env[i].mutex);
  }
}

/**
 * Return true if this federate has resigned, in which case the RTI closing
 * the connection is part of normal termination rather than a failure.
 */
static bool has_resigned(void) { return lf_atomic_val_compare_and_swap(&_fed.resigned, 0, 0) != 0; }

/**
 * Thread that listens for network abstraction inputs from the RTI.
 * When messages arrive, this calls the appropriate handler.
 * @param args Ignored
 */
static void* listen_to_rti_net(void* args) {
  (void)args;
  initialize_lf_thread_id();
  // Buffer for incoming messages.
  // This does not constrain the message size
  // because the message will be put into malloc'd memory.
  unsigned char buffer[FED_COM_BUFFER_SIZE];

  // Listen for messages from the federate.
  while (!_lf_termination_executed) {
    // Check whether the RTI network abstraction is still valid.
    if (_fed.net_to_RTI == NULL || !is_net_open(_fed.net_to_RTI)) {
      if (has_resigned()) {
        LF_PRINT_LOG("Connection to the RTI closed after resigning.");
        return NULL;
      }
      lf_print_warning("network connection to the RTI unexpectedly closed.");
      handle_rti_failed_message(true);
      return NULL;
    }
    // Read one byte to get the message type.
    // This will exit if the read fails.
    int read_failed = read_from_net(_fed.net_to_RTI, 1, buffer);
    if (read_failed != 0 && has_resigned()) {
      LF_PRINT_LOG("Connection to the RTI closed after resigning.");
      close_net(_fed.net_to_RTI, false);
      return NULL;
    } else if (read_failed < 0) {
      lf_print_error("Connection to the RTI was closed by the RTI with an error.");
      close_net(_fed.net_to_RTI, false);
      handle_rti_failed_message(true);
      return NULL;
    } else if (read_failed > 0) {
      // EOF received.
      lf_print_info("Connection to the RTI closed with an EOF.");
      close_net(_fed.net_to_RTI, false);
      handle_rti_failed_message(false);
      return NULL;
    }
    switch (buffer[0]) {
    case MSG_TYPE_TAGGED_MESSAGE:
      if (handle_tagged_message(_fed.net_to_RTI, -1)) {
        // Failures to complete the read of messages from the RTI are fatal.
        lf_print_error_and_exit("Failed to complete the reading of a message from the RTI.");
      }
      break;
    case MSG_TYPE_TAG_ADVANCE_GRANT:
      handle_tag_advance_grant();
      break;
    case MSG_TYPE_PROVISIONAL_TAG_ADVANCE_GRANT:
      handle_provisional_tag_advance_grant();
      break;
    case MSG_TYPE_STOP_REQUEST:
      handle_stop_request_message();
      break;
    case MSG_TYPE_STOP_GRANTED:
      handle_stop_granted_message();
      break;
    case MSG_TYPE_STOP:
      handle_stop();
      break;
    case MSG_TYPE_PORT_ABSENT:
      if (handle_port_absent_message(_fed.net_to_RTI, -1)) {
        // Failures to complete the read of absent messages from the RTI are fatal.
        lf_print_error_and_exit("Failed to complete the reading of an absent message from the RTI.");
      }
      break;
    case MSG_TYPE_DOWNSTREAM_NEXT_EVENT_TAG:
      handle_downstream_next_event_tag();
      break;
    case MSG_TYPE_FAILED:
      handle_rti_failed_message(true);
      // Return so lf_terminate_execution() can join this thread. Do not read
      // further: the RTI is closing the connection.
      return NULL;
    case MSG_TYPE_UPSTREAM_CONNECTED:
      handle_upstream_connected_message();
      break;
    case MSG_TYPE_UPSTREAM_DISCONNECTED:
      handle_upstream_disconnected_message();
      break;
    case MSG_TYPE_DOWNSTREAM_CONNECTED:
      handle_downstream_connected_message();
      break;
    case MSG_TYPE_DOWNSTREAM_DISCONNECTED:
      handle_downstream_disconnected_message();
      break;
    case MSG_TYPE_CLOCK_SYNC_T1:
    case MSG_TYPE_CLOCK_SYNC_T4:
      lf_print_error("Federate %d received unexpected clock sync message from RTI.", _lf_my_fed_id);
      break;
    default:
      lf_print_error_and_exit("Received from RTI an unrecognized message type: %hhx.", buffer[0]);
      // Trace the event when tracing is enabled
      tracepoint_federate_from_rti(receive_UNIDENTIFIED, _lf_my_fed_id, NULL);
    }
  }
  return NULL;
}

/**
 * Modify the specified tag, if necessary, to be an earlier tag based
 * on the current physical time. The earlier tag is necessary if this federate
 * has downstream federates and also has physical actions that may trigger
 * outputs.  In that case, the earlier tag will be the current physical time
 * plus the minimum delay on all such physical actions plus any other delays
 * along the path from the triggering physical action to the output port
 * minus one nanosecond. The modified tag is assured of being less than any
 * output tag that might later be produced.
 * @param tag A pointer to the proposed NET.
 * @return True if this federate requires this modification and the tag was
 *  modified.
 */
static bool bounded_NET(tag_t* tag) {
  // The tag sent by this function is a promise that, absent
  // inputs from another federate, this federate will not produce events
  // earlier than t. But if there are downstream federates and there is
  // a physical action (not counting receivers from upstream federates),
  // then we can only promise up to current physical time (plus the minimum
  // of all minimum delays on the physical actions).
  // In this case, we send a NET message with the current physical time
  // to permit downstream federates to advance. To avoid
  // overwhelming the network, this NET message should be sent periodically
  // at specified intervals controlled by the target parameter
  // coordination-options: {advance-message-interval: time units}.
  // The larger the interval, the more downstream federates will lag
  // behind real time, but the less network traffic. If this option is
  // missing, we issue a warning message suggesting that a redesign
  // might be in order so that outputs don't depend on physical actions.
  LF_PRINT_DEBUG("Checking NET to see whether it should be bounded by physical time."
                 " Min delay from physical action: " PRINTF_TIME ".",
                 _fed.min_delay_from_physical_action_to_federate_output);
  if (_fed.min_delay_from_physical_action_to_federate_output >= 0LL && _fed.has_downstream) {
    // There is a physical action upstream of some output from this
    // federate, and there is at least one downstream federate.
    // Compare the tag to the current physical time.
    instant_t physical_time = lf_time_physical();
    if (physical_time + _fed.min_delay_from_physical_action_to_federate_output < tag->time) {
      // Can only promise up and not including this new time:
      tag->time = physical_time + _fed.min_delay_from_physical_action_to_federate_output - 1L;
      tag->microstep = 0;
      LF_PRINT_LOG("Has physical actions that bound NET to " PRINTF_TAG ".", tag->time - start_time, tag->microstep);
      return true;
    }
  }
  return false;
}

//////////////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////////////
// Public functions (declared in reactor.h)
// An empty version of this function is code generated for unfederated execution.

/**
 * Close network abstractions used to communicate with other federates, if they are open,
 * and send a MSG_TYPE_RESIGN message to the RTI. This implements the function
 * defined in reactor.h. For unfederated execution, the code generator
 * generates an empty implementation.
 * @param env The environment of the federate
 */
void lf_terminate_execution(environment_t* env) {
  assert(env != GLOBAL_ENVIRONMENT);

  // For an abnormal termination (e.g. a SIGINT), we need to send a
  // MSG_TYPE_FAILED message to the RTI, but we should not acquire a mutex.
  // If the RTI already reported failure, skip both sends. The peer is gone,
  // and a failed write calls exit() from this atexit handler.
  if (_fed.net_to_RTI != NULL && !lf_rti_has_failed()) {
    if (_lf_normal_termination) {
      tracepoint_federate_to_rti(send_RESIGN, _lf_my_fed_id, &env->current_tag);
      send_resign_signal();
    } else {
      tracepoint_federate_to_rti(send_FAILED, _lf_my_fed_id, &env->current_tag);
      send_failed_signal();
    }
  }

  LF_PRINT_DEBUG("Closing incoming P2P network abstractions.");
  // Close connections to unblock any listener threads that are blocking on reads,
  // but do NOT free the memory yet because listener threads hold local pointers.
  for (int i = 0; i < NUMBER_OF_FEDERATES; i++) {
    close_net(_fed.net_for_inbound_p2p_connections[i], false);
  }

  // Check for all outgoing physical connections in
  // _fed.net_for_outbound_p2p_connections and
  // if the network abstraction ID is not NULL, the connection is still open.
  // Send an EOF by closing the network abstraction here.
  for (int i = 0; i < NUMBER_OF_FEDERATES; i++) {
    close_outbound_net(i);
  }

  LF_PRINT_DEBUG("Waiting for inbound p2p network abstraction listener threads.");
  // Wait for each inbound network abstraction listener thread to close.
  if (_fed.number_of_inbound_p2p_connections > 0 && _fed.inbound_net_listeners != NULL) {
    LF_PRINT_LOG("Waiting for %zu threads listening for incoming messages to exit.",
                 _fed.number_of_inbound_p2p_connections);
    for (size_t i = 0; i < _fed.number_of_inbound_p2p_connections; i++) {
      // Ignoring errors here.
      lf_thread_join(_fed.inbound_net_listeners[i], NULL);
    }
  }

  LF_PRINT_DEBUG("Waiting for RTI's network abstraction listener threads.");
  // Wait for the thread listening for messages from the RTI to close.
  lf_thread_join(_fed.RTI_net_listener, NULL);

  // All listener threads have now exited. Safe to free network abstraction memory.
  for (int i = 0; i < NUMBER_OF_FEDERATES; i++) {
    free_net(_fed.net_for_inbound_p2p_connections[i]);
    _fed.net_for_inbound_p2p_connections[i] = NULL;
  }
  free_net(_fed.net_to_RTI);
  _fed.net_to_RTI = NULL;

  // For abnormal termination, there is no need to free memory.
  if (_lf_normal_termination) {
    LF_PRINT_DEBUG("Freeing memory occupied by the federate.");
    free(_fed.inbound_net_listeners);
    free(federation_metadata.rti_host);
    free(federation_metadata.rti_user);
  }
}

//////////////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////////////
// Public functions (declared in federate.h, in alphabetical order)

void lf_connect_to_federate(uint16_t remote_federate_id, tag_t joined_tag, int32_t port, uint32_t ip_address) {

  bool is_transient = lf_tag_compare(joined_tag, NEVER_TAG) > 0;

  struct in_addr host_ip_addr;
  host_ip_addr.s_addr = (in_addr_t)ip_address;
  instant_t start_connect = lf_time_physical();

  // If the port number is provided, then simply record the joined tag.
  // Otherwise, ask the RTI for the port number and IP address.
  if (port != -1) {
    LF_MUTEX_LOCK(&lf_outbound_net_mutex);
    // This should be set while holding the mutex.
    _fed.downstream_p2p_joined_tag[remote_federate_id] = joined_tag;
    LF_MUTEX_UNLOCK(&lf_outbound_net_mutex);
  } else {
    // Iterate until we get a valid port number from the RTI or time out.
    // If the remote federate is transient, execute only once, even if the RTI
    // does not reply with a valid port number.
    while (port == -1 && !_lf_termination_executed) {
      // The buffer is used for both sending and receiving replies.
      // The size is what is needed for receiving replies.
      unsigned char buffer[sizeof(int32_t) + INET_ADDRSTRLEN + 1];

      buffer[0] = MSG_TYPE_ADDRESS_QUERY;
      encode_uint16(remote_federate_id, &(buffer[1]));
      // Indicate whether the remote federate being queried is transient.
      buffer[1 + sizeof(uint16_t)] = is_transient ? 1 : 0;

      LF_PRINT_DEBUG("Sending address query for federate %d.", remote_federate_id);
      // Trace the event when tracing is enabled
      tracepoint_federate_to_rti(send_ADR_QR, _lf_my_fed_id, NULL);

      LF_MUTEX_LOCK(&lf_outbound_net_mutex);
      // This should be set while holding the mutex.
      _fed.downstream_p2p_joined_tag[remote_federate_id] = joined_tag;

      if (lf_rti_has_failed()) {
        LF_MUTEX_UNLOCK(&lf_outbound_net_mutex);
        return;
      }
      int query_failed = write_to_net_close_on_error(_fed.net_to_RTI, 1 + sizeof(uint16_t) + 1, buffer);
      LF_MUTEX_UNLOCK(&lf_outbound_net_mutex);
      if (query_failed) {
        lf_print_error("Failed to send address query for federate %d to RTI.", remote_federate_id);
        lf_atomic_bool_compare_and_swap(&_fed.rti_failed, 0, 1);
        return;
      }

      // Read RTI's response.
      read_from_net_fail_on_error(_fed.net_to_RTI, sizeof(int32_t) + 1, buffer,
                                  "Failed to read the requested port number for federate %d from RTI.",
                                  remote_federate_id);

      if (buffer[0] != MSG_TYPE_ADDRESS_QUERY_REPLY) {
        // The RTI listener can be inside this exchange when a transient
        // downstream federate connects. MSG_TYPE_FAILED must not call exit()
        // from that thread; the byte has already been consumed here.
        if (buffer[0] == MSG_TYPE_FAILED) {
          handle_rti_failed_message(true);
          return;
        }
        lf_print_error_and_exit("Unexpected reply of type %hhu from RTI (see net_common.h).", buffer[0]);
      }
      port = extract_int32(&buffer[1]);

      read_from_net_fail_on_error(_fed.net_to_RTI, sizeof(host_ip_addr), (unsigned char*)&host_ip_addr,
                                  "Failed to read the IP address for federate %d from RTI.", remote_federate_id);
      tracepoint_federate_from_rti(receive_ADR_QR_REP, _lf_my_fed_id, NULL);

      // A reply of -1 for the port means that the RTI does not know
      // the port number of the remote federate, presumably because the
      // remote federate has not yet sent an MSG_TYPE_ADDRESS_ADVERTISEMENT message to the RTI.
      // Sleep for some time before retrying, but only if the remote federate is not transient.
      if (port == -1 && !is_transient) {
        if (CHECK_TIMEOUT(start_connect, CONNECT_TIMEOUT)) {
          lf_print_error_and_exit("TIMEOUT obtaining IP/port for federate %d from the RTI.", remote_federate_id);
        }
        // Wait ADDRESS_QUERY_RETRY_INTERVAL nanoseconds.
        lf_sleep(ADDRESS_QUERY_RETRY_INTERVAL);
      } else if (port == -1 && is_transient) {
        // For transient federates, we only execute once, as a request registration. If the RTI does
        // not reply with a valid port number, we treat it normally and return.
        return;
      }
    }
  }
  assert(port < 65536);
  assert(port > 0);
  uint16_t uport = (uint16_t)port;

#ifdef COMM_TYPE_TCP
  socket_connection_params_t params = {0};
  params.type = TCP;
  params.port = uport;
  params.server_ip_addr = &host_ip_addr;
#elif defined(COMM_TYPE_SST)
  sst_connection_params_t params = {0};
  params.socket_params.type = TCP;
  params.socket_params.port = uport;
  params.socket_params.server_ip_addr = &host_ip_addr;
  params.target = SST_FEDERATE;
#elif defined(COMM_TYPE_TLS)
  tls_connection_params_t params = {0};
  params.socket_params.type = TCP;
  params.socket_params.port = uport;
  params.socket_params.server_ip_addr = &host_ip_addr;
#endif

  // Avoid opening a duplicate outbound connection to the same federate. More than one trigger
  // can request a connection to a transient downstream federate: the startup outbound loop may
  // obtain a valid port and connect, and the RTI may (concurrently or subsequently) send a
  // MSG_TYPE_DOWNSTREAM_CONNECTED notification for the same join. A duplicate live connection
  // would push the remote federate beyond its expected inbound P2P connection count and cause it
  // to abort. However, only skip when the recorded connection is still open: a stale, closed
  // connection (e.g., left behind when the transient previously resigned) must be replaced so the
  // transient can be reached again after it rejoins.
  LF_MUTEX_LOCK(&lf_outbound_net_mutex);
  net_abstraction_t existing = _fed.net_for_outbound_p2p_connections[remote_federate_id];
  bool existing_is_open = existing != NULL && is_net_open(existing);
  if (!existing_is_open) {
    // Drop any stale reference so a fresh connection can be recorded below.
    _fed.net_for_outbound_p2p_connections[remote_federate_id] = NULL;
  }
  LF_MUTEX_UNLOCK(&lf_outbound_net_mutex);
  if (existing_is_open) {
    LF_PRINT_LOG("Outbound P2P connection to federate %d is already established. Not reconnecting.",
                 remote_federate_id);
    return;
  }
  if (existing != NULL) {
    // The previously recorded connection is closed; release it before reconnecting.
    shutdown_net(existing, false);
  }

  net_abstraction_t net = connect_to_net((net_params_t)&params);
  if (net == NULL) {
    lf_print_error_and_exit("Failed to connect to federate.");
  }

  // Now that we have an IP address and port number, we can connect to the remote federate.
  // Iterate until we either successfully connect or we exceed the CONNECT_TIMEOUT
  start_connect = lf_time_physical();
  int result = -1;
  while (result < 0 && !_lf_termination_executed) {
    // Try again after some time if the connection failed.
    // Note that this should not really happen since the remote federate should be
    // accepting  connections. But possibly it will be busy (in process of accepting
    // another connection?). Hence, we retry.
    if (CHECK_TIMEOUT(start_connect, CONNECT_TIMEOUT)) {
      // If the remote federate is not accepting the connection after CONNECT_TIMEOUT
      // treat it as a soft error condition and return.
      lf_print_error("Failed to connect to federate %d with timeout: " PRINTF_TIME ". Giving up.", remote_federate_id,
                     CONNECT_TIMEOUT);
      if (net != NULL) {
        shutdown_net(net, false);
      }
      return;
    }

    // Check whether the RTI is still there.
    if (rti_failed()) {
      break;
    }

    // (Re)establish the TCP connection. On the first iteration this is the connection opened
    // above. After a connection reset by the remote federate (handled below), net is NULL and
    // we open a fresh connection before retrying the handshake.
    if (net == NULL) {
      net = connect_to_net((net_params_t)&params);
      if (net == NULL) {
        lf_print_error_and_exit("Failed to connect to federate.");
      }
    }

    // Send the federate ID to the remote federate.
    size_t buffer_length = 1 + sizeof(uint16_t) + 1 + 1;
    unsigned char buffer[buffer_length];
    buffer[0] = MSG_TYPE_P2P_SENDING_FED_ID;
    if (_lf_my_fed_id == UINT16_MAX) {
      lf_print_error_and_exit("Too many federates! More than %d.", UINT16_MAX - 1);
    }
    encode_uint16((uint16_t)_lf_my_fed_id, (unsigned char*)&(buffer[1]));
    buffer[1 + sizeof(uint16_t)] = _fed.is_transient ? 1 : 0;
    unsigned char federation_id_length = (unsigned char)strnlen(federation_metadata.federation_id, 255);
    buffer[sizeof(uint16_t) + 2] = federation_id_length;
    // Trace the event when tracing is enabled
    tracepoint_federate_to_federate(send_FED_ID, _lf_my_fed_id, remote_federate_id, NULL);

    // No need for a mutex because we have the only handle on the network abstraction.
    write_to_net_fail_on_error(net, buffer_length, buffer, NULL, "Failed to send fed_id to federate %d.",
                               remote_federate_id);
    write_to_net_fail_on_error(net, federation_id_length, (unsigned char*)federation_metadata.federation_id, NULL,
                               "Failed to send federation id to federate %d.", remote_federate_id);

    // For transient downstream connections, a connection reset from the remote side
    // (e.g. macOS resets the TCP connection if the accept loop hasn't run yet) is a soft
    // error. Using the non-fatal read here prevents a spurious fatal exit on macOS.
    int ack_read_failed = read_from_net(net, 1, (unsigned char*)buffer);
    if (ack_read_failed) {
      if (is_transient) {
        // The remote transient federate may not have run its accept loop yet, so its socket
        // layer reset our connection. Close the reset connection and retry the handshake
        // (bounded by CONNECT_TIMEOUT). We must retry here rather than give up: the RTI sends
        // MSG_TYPE_DOWNSTREAM_CONNECTED only once per join and does not resend it, so waiting
        // for another notification would leave this federate permanently unable to reach the
        // transient, silently dropping every message addressed to it.
        lf_print_warning("Failed to read response from transient federate %d. Connection may have been reset. "
                         "Retrying.",
                         remote_federate_id);
        shutdown_net(net, false);
        net = NULL;
        result = -1;
        lf_sleep(ADDRESS_QUERY_RETRY_INTERVAL);
        continue;
      }
      lf_print_error_and_exit("Failed to read response from federate %d in response to sending fed_id.",
                              remote_federate_id);
    }
    if (buffer[0] == MSG_TYPE_REJECT) {
      // Get the error code.
      read_from_net_fail_on_error(net, 1, (unsigned char*)buffer,
                                  "Failed to read error code from federate %d in response to sending fed_id.",
                                  remote_federate_id);
      lf_print_error("Received MSG_TYPE_REJECT message from remote federate (error code: %d).", buffer[0]);
      result = -1;
      // Wait ADDRESS_QUERY_RETRY_INTERVAL nanoseconds.
      lf_sleep(ADDRESS_QUERY_RETRY_INTERVAL);
      lf_print_warning("Could not connect to federate %d. Will try again every " PRINTF_TIME "nanoseconds.\n",
                       remote_federate_id, ADDRESS_QUERY_RETRY_INTERVAL);
      continue;
    } else if (buffer[0] == MSG_TYPE_TAG) {
      // Drain the tag payload from the tag message.
      unsigned char tag_buffer[sizeof(instant_t) + sizeof(microstep_t)];
      read_from_net_fail_on_error(net, sizeof(tag_buffer), tag_buffer,
                                  "Failed to read tag from MSG_TYPE_TAG from federate %d.", remote_federate_id);
      tag_t t = extract_tag(tag_buffer);
      if (lf_tag_compare(t, temp_effective_start_tag) > 0) {
        temp_effective_start_tag = t;
      }
      lf_print_info("Connected to federate %d, port %hu.", remote_federate_id, uport);
      // Trace the event when tracing is enabled
      tracepoint_federate_to_federate(receive_TAG, _lf_my_fed_id, remote_federate_id, &t);
      break;
    } else {
      // Message type must be MSG_TYPE_ACK.
      lf_print_info("Connected to federate %d, port %hu.", remote_federate_id, uport);
      // Trace the event when tracing is enabled
      tracepoint_federate_to_federate(receive_ACK, _lf_my_fed_id, remote_federate_id, NULL);
      break;
    }
  }
  // Once we set this variable, then all future calls to close() on this
  // network abstraction should reset it to NULL within a critical section.
  _fed.net_for_outbound_p2p_connections[remote_federate_id] = net;
}

__attribute__((weak)) void lf_network_up(void) {}

void lf_connect_to_rti(const char* hostname, int port) {
  lf_network_up();
  LF_PRINT_LOG("Connecting to the RTI.");

  // Override passed hostname and port if passed as runtime arguments.
  hostname = federation_metadata.rti_host ? federation_metadata.rti_host : hostname;
  port = federation_metadata.rti_port >= 0 ? federation_metadata.rti_port : port;

#ifdef COMM_TYPE_TCP
  socket_connection_params_t params = {0};
  params.type = TCP;
  params.port = port;
  params.server_hostname = hostname;
#elif defined(COMM_TYPE_SST)
  sst_connection_params_t params = {0};
  params.socket_params.type = TCP;
  params.socket_params.port = port;
  params.socket_params.server_hostname = hostname;
  params.target = SST_RTI;
#elif defined(COMM_TYPE_TLS)
  tls_connection_params_t params = {0};
  params.socket_params.type = TCP;
  params.socket_params.port = port;
  params.socket_params.server_hostname = hostname;
#endif

  net_abstraction_t net = connect_to_net((net_params_t)&params);
  if (net == NULL) {
    lf_print_error_and_exit("Failed to connect to RTI.");
  }
  _fed.net_to_RTI = net;

  instant_t start_connect = lf_time_physical();
  while (!CHECK_TIMEOUT(start_connect, CONNECT_TIMEOUT) && !_lf_termination_executed) {

    // Have connected to an RTI, but not sure it's the right RTI.
    // Send a MSG_TYPE_FED_IDS or MSG_TYPE_TRANSIENT_FED_IDS message and wait for a reply.
    // Notify the RTI of the ID of this federate and its federation.

#ifdef FEDERATED_AUTHENTICATED
    LF_PRINT_LOG("Connected to an RTI. Performing HMAC-based authentication using federation ID.");
    if (perform_hmac_authentication()) {
      if (port == 0) {
        continue; // Try again with a new port.
      } else {
        // No point in trying again because it will be the same port.
        lf_print_error_and_exit("Authentication failed.");
      }
    }
#else
    LF_PRINT_LOG("Connected to an RTI. Sending federation ID for authentication.");
#endif

    unsigned char buffer[MSG_TYPE_FED_IDS_LENGTH];
    // Send the message type first.
    if (_fed.is_transient) {
      buffer[0] = MSG_TYPE_TRANSIENT_FED_IDS;
    } else {
      buffer[0] = MSG_TYPE_FED_IDS;
    }

    // Next send the federate ID.
    if (_lf_my_fed_id == UINT16_MAX) {
      lf_print_error_and_exit("Too many federates! More than %d.", UINT16_MAX - 1);
    }
    encode_uint16((uint16_t)_lf_my_fed_id, &buffer[1]);

    // Next send the federation ID length.
    // The federation ID is limited to 255 bytes.
    size_t federation_id_length = strnlen(federation_metadata.federation_id, 255);
    buffer[1 + sizeof(uint16_t)] = (unsigned char)(federation_id_length & 0xff);

    // Trace the event when tracing is enabled
    tracepoint_federate_to_rti(send_FED_ID, _lf_my_fed_id, NULL);

    // No need for a mutex here because no other threads are writing to this network abstraction.
    if (write_to_net(_fed.net_to_RTI, MSG_TYPE_FED_IDS_LENGTH, buffer)) {
      continue; // Try again, possibly on a new port.
    }

    // Next send the federation ID itself.
    if (write_to_net(_fed.net_to_RTI, federation_id_length, (unsigned char*)federation_metadata.federation_id)) {
      continue; // Try again.
    }

    // Wait for a response.
    // The response will be MSG_TYPE_REJECT if the federation ID doesn't match.
    // Otherwise, it will be MSG_TYPE_ACK.
    unsigned char response;

    LF_PRINT_DEBUG("Waiting for response to federation ID from the RTI.");

    if (read_from_net(_fed.net_to_RTI, 1, &response)) {
      continue; // Try again.
    }
    if (response == MSG_TYPE_REJECT) {
      // Trace the event when tracing is enabled
      tracepoint_federate_from_rti(receive_REJECT, _lf_my_fed_id, NULL);
      // Read one more byte to determine the cause of rejection.
      unsigned char cause;
      read_from_net_fail_on_error(_fed.net_to_RTI, 1, &cause, "Failed to read the cause of rejection by the RTI.");
      if (cause == (unsigned char)FEDERATION_ID_DOES_NOT_MATCH || cause == (unsigned char)WRONG_SERVER) {
        lf_print_warning("Connected to the wrong RTI. Will try again");
        continue;
      }
    } else if (response == MSG_TYPE_ACK) {
      // Trace the event when tracing is enabled
      tracepoint_federate_from_rti(receive_ACK, _lf_my_fed_id, NULL);
      LF_PRINT_LOG("Received acknowledgment from the RTI.");
      break;
    } else if (response == MSG_TYPE_RESIGN) {
      lf_print_warning("RTI resigned. Will try again");
      continue;
    } else if (response == MSG_TYPE_UPSTREAM_CONNECTED) {
      handle_upstream_connected_message();
    } else if (response == MSG_TYPE_UPSTREAM_DISCONNECTED) {
      handle_upstream_disconnected_message();
    } else {
      lf_print_warning("RTI on port %d gave unexpected response %u. Will try again", port, response);
      continue;
    }
  }

  // Call a generated (external) function that sends information
  // about connections between this federate and other federates
  // where messages are routed through the RTI.
  // @see MSG_TYPE_NEIGHBOR_STRUCTURE in net_common.h
  lf_send_neighbor_structure_to_RTI(_fed.net_to_RTI);

  uint16_t udp_port = setup_clock_synchronization_with_rti();

  // Write the returned port number to the RTI
  unsigned char UDP_port_number[1 + sizeof(uint16_t)];
  UDP_port_number[0] = MSG_TYPE_UDP_PORT;
  encode_uint16(udp_port, &(UDP_port_number[1]));
  write_to_net_fail_on_error(_fed.net_to_RTI, 1 + sizeof(uint16_t), UDP_port_number, NULL,
                             "Failed to send the UDP port number to the RTI.");
}

void lf_create_server(int specified_port) {
  assert(specified_port <= UINT16_MAX && specified_port >= 0);

  net_abstraction_t server_net = initialize_net();
  set_my_port(server_net, specified_port);
  if (create_server(server_net)) {
    lf_print_error_system_failure("Failed to create server: %s.", strerror(errno));
  };
  _fed.server_net = server_net;
  // Get the final server port to send to the RTI on an MSG_TYPE_ADDRESS_ADVERTISEMENT message.
  int32_t server_port = get_my_port(server_net);

  LF_PRINT_LOG("Server for communicating with other federates started using port %d.", server_port);

  // Send the server port number to the RTI
  // on an MSG_TYPE_ADDRESS_ADVERTISEMENT message (@see net_common.h).
  unsigned char buffer[sizeof(int32_t) + 1];
  buffer[0] = MSG_TYPE_ADDRESS_ADVERTISEMENT;
  encode_int32(server_port, &(buffer[1]));

  // Trace the event when tracing is enabled
  tracepoint_federate_to_rti(send_ADR_AD, _lf_my_fed_id, NULL);

  // No need for a mutex because we have the only handle on this network abstraction.
  write_to_net_fail_on_error(_fed.net_to_RTI, sizeof(int32_t) + 1, (unsigned char*)buffer, NULL,
                             "Failed to send address advertisement.");

  LF_PRINT_DEBUG("Sent port %d to the RTI.", server_port);
}

void lf_enqueue_port_absent_reactions(environment_t* env) {
  assert(env != GLOBAL_ENVIRONMENT);
#ifdef FEDERATED_CENTRALIZED
  if (!_fed.has_downstream) {
    // This federate is not connected to any downstream federates via a
    // logical connection. No need to trigger port absent
    // reactions.
    return;
  }
#endif
  LF_PRINT_DEBUG("Enqueueing port absent reactions at time " PRINTF_TIME ".", (env->current_tag.time - start_time));
  if (num_port_absent_reactions == 0) {
    LF_PRINT_DEBUG("No port absent reactions.");
    return;
  }
  for (size_t i = 0; i < num_port_absent_reactions; i++) {
    reaction_t* reaction = port_absent_reaction[i];
    if (reaction && reaction->status == inactive) {
      LF_PRINT_DEBUG("Inserting port absent reaction on reaction queue.");
      lf_scheduler_trigger_reaction(env->scheduler, reaction, -1);
    }
  }
}

void* lf_handle_p2p_connections_from_federates(void* env_arg) {
  LF_ASSERT_NON_NULL(env_arg);
  size_t received_federates = 0;
  // Allocate memory to store thread IDs.
  _fed.inbound_net_listeners = (lf_thread_t*)calloc(_fed.number_of_inbound_p2p_connections, sizeof(lf_thread_t));

  // Map each remote federate ID to its slot in inbound_net_listeners.
  // Allows transient reconnections to reuse the same slot rather than
  // overrunning the array. -1 means no slot has been assigned yet.
  int fed_id_to_slot[NUMBER_OF_FEDERATES];
  for (int k = 0; k < NUMBER_OF_FEDERATES; k++) {
    fed_id_to_slot[k] = -1;
  }

  while (!_lf_termination_executed) {
    // Case where all inbound connections are to persistent federates
    if (received_federates == _fed.number_of_inbound_p2p_connections && _fed.number_of_inbound_p2p_transients == 0) {
      return NULL;
    }
    // Wait for an incoming connection request.
    net_abstraction_t net = accept_net(_fed.server_net);
    if (net == NULL) {
      lf_print_warning("Federate failed to accept the network abstraction.");
      lf_sleep(CONNECT_RETRY_INTERVAL);
      continue;
    }
    LF_PRINT_LOG("Accepted new connection from remote federate.");

    size_t header_length = 1 + sizeof(uint16_t) + 1 + 1;
    unsigned char buffer[header_length];
    int read_failed = read_from_net(net, header_length, (unsigned char*)&buffer);
    if (read_failed || buffer[0] != MSG_TYPE_P2P_SENDING_FED_ID) {
      lf_print_warning(
          "Federate received invalid first message on P2P network abstraction. Closing network abstraction.");
      if (read_failed == 0) {
        // Wrong message received.
        unsigned char response[2];
        response[0] = MSG_TYPE_REJECT;
        response[1] = (unsigned char)WRONG_SERVER;
        // Trace the event when tracing is enabled
        tracepoint_federate_to_federate(send_REJECT, _lf_my_fed_id, -3, NULL);
        // Ignore errors on this response.
        write_to_net(net, 2, response);
      }
      shutdown_net(net, false);
      continue;
    }

    // Get the federation ID and check it.
    unsigned char federation_id_length = buffer[header_length - 1];
    char remote_federation_id[federation_id_length];
    read_failed = read_from_net(net, federation_id_length, (unsigned char*)remote_federation_id);
    if (read_failed || (strncmp(federation_metadata.federation_id, remote_federation_id,
                                strnlen(federation_metadata.federation_id, 255)) != 0)) {
      lf_print_warning("Received invalid federation ID. Closing network abstraction.");
      if (read_failed == 0) {
        unsigned char response[2];
        response[0] = MSG_TYPE_REJECT;
        response[1] = (unsigned char)FEDERATION_ID_DOES_NOT_MATCH;
        // Trace the event when tracing is enabled
        tracepoint_federate_to_federate(send_REJECT, _lf_my_fed_id, -3, NULL);
        // Ignore errors on this response.
        write_to_net(net, 2, response);
      }
      shutdown_net(net, false);
      continue;
    }

    // Extract the ID of the sending federate.
    uint16_t remote_fed_id = extract_uint16((unsigned char*)&(buffer[1]));
    bool remote_fed_is_transient = buffer[1 + sizeof(uint16_t)];
    _fed.upstream_fed_is_transient[remote_fed_id] = remote_fed_is_transient;
    if (remote_fed_is_transient) {
      LF_PRINT_DEBUG("Received sending federate ID %d, which is transient.", remote_fed_id);
    } else {
      LF_PRINT_DEBUG("Received sending federate ID %d, which is persistent.", remote_fed_id);
    }

    // Trace the event when tracing is enabled
    tracepoint_federate_to_federate(receive_FED_ID, _lf_my_fed_id, remote_fed_id, NULL);

    // Once we record the network abstraction here, all future calls to close() on
    // the network abstraction should be done while holding the net_mutex, and this array
    // element should be reset to NULL during that critical section.
    // Otherwise, there can be race condition where, during termination,
    // two threads attempt to simultaneously close the network abstraction.
    _fed.net_for_inbound_p2p_connections[remote_fed_id] = net;
    _fed.upstream_fed_is_connected[remote_fed_id] = true;

    // Determine the listener-array slot and start the listener thread BEFORE sending the
    // ACK. This ensures the source cannot start delivering messages (at start_time) before
    // the inbound listener thread exists.
    LF_MUTEX_LOCK(&lf_outbound_net_mutex);

    // Determine the listener-array slot for this federate.
    // Transient reconnections reuse the existing slot (and join the old, already-exited
    // listener thread) so that inbound_net_listeners stays within its allocated bounds.
    // First connections from any federate claim the next available slot.
    size_t listener_slot;
    if (remote_fed_is_transient && fed_id_to_slot[remote_fed_id] >= 0) {
      // Reuse the existing slot. The previous listener exited when the transient
      // resigned and closed its socket; join it to reclaim the thread handle.
      listener_slot = (size_t)fed_id_to_slot[remote_fed_id];
      // Join outside the mutex: the old thread reads from the (now-closed) previous
      // socket, so it will exit promptly without needing any lock.
      LF_MUTEX_UNLOCK(&lf_outbound_net_mutex);
      lf_thread_join(_fed.inbound_net_listeners[listener_slot], NULL);
      LF_MUTEX_LOCK(&lf_outbound_net_mutex);
    } else {
      // First connection from this federate: guard against array overrun, then
      // claim the next slot.
      if (received_federates >= _fed.number_of_inbound_p2p_connections) {
        LF_MUTEX_UNLOCK(&lf_outbound_net_mutex);
        lf_print_error_and_exit("More inbound P2P connections than expected (%zu).",
                                _fed.number_of_inbound_p2p_connections);
      }
      listener_slot = received_federates;
      fed_id_to_slot[remote_fed_id] = (int)listener_slot;
      received_federates++;
    }

    // Start a thread to listen for incoming messages from other federates.
    // The fed_id is a uint16_t, which we assume can be safely cast to and from void*.
    void* fed_id_arg = (void*)(uintptr_t)remote_fed_id;
    int result = lf_thread_create(&_fed.inbound_net_listeners[listener_slot], listen_to_federates, fed_id_arg);
    if (result != 0) {
      // Failed to create a listening thread.
      shutdown_net(_fed.net_for_inbound_p2p_connections[remote_fed_id], false);
      _fed.net_for_inbound_p2p_connections[remote_fed_id] = NULL;
      lf_print_error_and_exit("Failed to create a thread to listen for incoming physical connection. Error code: %d.",
                              result);
    }

    // Send ACK after the listener thread exists so the source cannot start sending
    // messages before this federate has a thread ready to receive them.
    unsigned char response[MSG_TYPE_TAG_LENGTH];
    if (remote_fed_is_transient && (lf_tag_compare(effective_start_tag, NEVER_TAG) != 0)) {
      environment_t* env;
      _lf_get_environments(&env);
      response[0] = MSG_TYPE_TAG;
      encode_tag(&response[1], env->current_tag);
      tracepoint_federate_to_federate(send_TAG, _lf_my_fed_id, remote_fed_id, &(env->current_tag));
      write_to_net_fail_on_error(_fed.net_for_inbound_p2p_connections[remote_fed_id], MSG_TYPE_TAG_LENGTH, response,
                                 &lf_outbound_net_mutex, "Failed to write MSG_TYPE_TAG in response to federate %d.",
                                 remote_fed_id);
    } else {
      response[0] = MSG_TYPE_ACK;
      tracepoint_federate_to_federate(send_ACK, _lf_my_fed_id, remote_fed_id, NULL);
      write_to_net_fail_on_error(_fed.net_for_inbound_p2p_connections[remote_fed_id], 1, response,
                                 &lf_outbound_net_mutex, "Failed to write MSG_TYPE_ACK in response to federate %d.",
                                 remote_fed_id);
    }
    LF_MUTEX_UNLOCK(&lf_outbound_net_mutex);
  }

  LF_PRINT_LOG("All %zu remote federates are connected.", _fed.number_of_inbound_p2p_connections);
  return NULL;
}

void lf_latest_tag_confirmed(tag_t tag_to_send) {
  environment_t* env;
  if (lf_tag_compare(_fed.last_sent_LTC, tag_to_send) >= 0) {
    return; // Already sent this or later tag.
  }
  _lf_get_environments(&env);
  if (!env->need_to_send_LTC) {
    LF_PRINT_LOG("Skip sending Latest Tag Confirmed (LTC) to the RTI because there was no tagged "
                 "message with the "
                 "tag " PRINTF_TAG " that this federate has received.",
                 tag_to_send.time - start_time, tag_to_send.microstep);
    return;
  }
  LF_PRINT_LOG("Sending Latest Tag Confirmed (LTC) " PRINTF_TAG " to the RTI.", tag_to_send.time - start_time,
               tag_to_send.microstep);
  send_tag(MSG_TYPE_LATEST_TAG_CONFIRMED, tag_to_send, false);
  _fed.last_sent_LTC = tag_to_send;
}

parse_rti_code_t lf_parse_rti_addr(const char* rti_addr) {
  rti_addr_info_t rti_addr_info = {0};
  extract_rti_addr_info(rti_addr, &rti_addr_info);
  if (!rti_addr_info.has_host && !rti_addr_info.has_port && !rti_addr_info.has_user) {
    return FAILED_TO_PARSE;
  }
  if (rti_addr_info.has_host) {
    if (validate_host(rti_addr_info.rti_host_str)) {
      char* rti_host = (char*)calloc(257, sizeof(char));
      strncpy(rti_host, rti_addr_info.rti_host_str, 256);
      federation_metadata.rti_host = rti_host;
    } else {
      return INVALID_HOST;
    }
  }
  if (rti_addr_info.has_port) {
    if (validate_port(rti_addr_info.rti_port_str)) {
      federation_metadata.rti_port = atoi(rti_addr_info.rti_port_str);
    } else {
      return INVALID_PORT;
    }
  }
  if (rti_addr_info.has_user) {
    if (validate_user(rti_addr_info.rti_user_str)) {
      char* rti_user = (char*)calloc(257, sizeof(char));
      strncpy(rti_user, rti_addr_info.rti_user_str, 256);
      federation_metadata.rti_user = rti_user;
    } else {
      return INVALID_USER;
    }
  }
  return SUCCESS;
}

void lf_reset_status_fields_on_input_port_triggers() {
  environment_t* env;
  _lf_get_environments(&env);
  tag_t now = lf_tag(env);
  for (size_t i = 0; i < _lf_action_table_size; i++) {
    if (lf_tag_compare(_lf_action_table[i]->trigger->last_known_status_tag, now) >= 0) {
      set_network_port_status(i, absent); // Default may be overriden to become present.
    } else {
      set_network_port_status(i, unknown);
    }
  }
  LF_PRINT_DEBUG("Resetting port status fields.");
  lf_update_max_level(_fed.last_TAG, _fed.is_last_TAG_provisional);
  lf_cond_broadcast(&lf_port_status_changed);
}

int lf_send_message(int message_type, unsigned short port, unsigned short federate, const char* next_destination_str,
                    size_t length, unsigned char* message) {
  unsigned char header_buffer[1 + sizeof(uint16_t) + sizeof(uint16_t) + sizeof(uint32_t)];
  // First byte identifies this as a timed message.
  if (message_type != MSG_TYPE_P2P_MESSAGE) {
    lf_print_error("lf_send_message: Unsupported message type (%d).", message_type);
    return -1;
  }

  header_buffer[0] = (unsigned char)message_type;
  // Next two bytes identify the destination port.
  // NOTE: Send messages little endian (network order), not big endian.
  encode_uint16(port, &(header_buffer[1]));

  // Next two bytes identify the destination federate.
  encode_uint16(federate, &(header_buffer[1 + sizeof(uint16_t)]));

  // The next four bytes are the message length.
  encode_uint32((uint32_t)length, &(header_buffer[1 + sizeof(uint16_t) + sizeof(uint16_t)]));

  LF_PRINT_LOG("Sending untagged message to %s.", next_destination_str);

  // Header:  message_type + port_id + federate_id + length of message + timestamp + microstep
  const int header_length = 1 + sizeof(uint16_t) + sizeof(uint16_t) + sizeof(uint32_t);

  // Use a mutex lock to prevent multiple threads from simultaneously sending.
  LF_MUTEX_LOCK(&lf_outbound_net_mutex);

  net_abstraction_t net = _fed.net_for_outbound_p2p_connections[federate];

#ifdef FEDERATED_DECENTRALIZED
  // If the destination is a transient federate, check whether it is connected and has started yet.
  // This must be done while holding the mutex.
  if (lf_tag_compare(_fed.downstream_p2p_joined_tag[federate], NEVER_TAG) > 0) {
    // Downstream is transient.
    if (net == NULL) {
      lf_print_info("The destination transient federate %d is not connected. Dropping message.", federate);
      LF_MUTEX_UNLOCK(&lf_outbound_net_mutex);
      return 0;
    }
  }
#endif

  if (net == NULL) {
    if (!_lf_termination_executed) {
      lf_print_warning("Network connection to %s is closed. Dropping the message.", next_destination_str);
    }
    LF_MUTEX_UNLOCK(&lf_outbound_net_mutex);
    return -1;
  }
  // Trace the event when tracing is enabled
  tracepoint_federate_to_federate(send_P2P_MSG, _lf_my_fed_id, federate, NULL);

  int result = write_to_net_close_on_error(net, header_length, header_buffer);
  if (result == 0) {
    // Header sent successfully. Send the body.
    result = write_to_net_close_on_error(net, length, message);
  }
  if (result != 0) {
    // Message did not send. Since this is used for physical connections, this is not critical.
    lf_print_warning("Failed to send message to %s. Dropping the message.", next_destination_str);
  }
  LF_MUTEX_UNLOCK(&lf_outbound_net_mutex);
  return result;
}

tag_t lf_send_next_event_tag(environment_t* env, tag_t tag, bool wait_for_reply) {
  assert(env != GLOBAL_ENVIRONMENT);
  while (true) {
    // Checked on every iteration, including after a wait. The listener sets
    // rti_failed before publishing FOREVER_TAG, so last_TAG may still be in
    // the past. FOREVER_TAG grants every tag the caller could be waiting on
    // without writing to the dead connection.
    if (lf_rti_has_failed()) {
      return FOREVER_TAG;
    }
    if (!_fed.has_downstream && !_fed.has_upstream) {
      // This federate is not connected (except possibly by physical links)
      // so there is no need for the RTI to get involved.

      // NOTE: If the event queue is empty, then the time argument is either
      // the timeout_time or FOREVER. If -fast is also set, then
      // it matters whether there are upstream federates connected by physical
      // connections, which do not affect _fed.has_upstream. Perhaps we
      // should not return immediately because
      // then the execution will hit its timeout_time and fail to receive any
      // messages sent by upstream federates.
      // However, -fast is really incompatible with federated execution with
      // physical connections, so I don't think we need to worry about this.
      LF_PRINT_DEBUG("Granted tag " PRINTF_TAG " because the federate has neither "
                     "upstream nor downstream federates.",
                     tag.time - start_time, tag.microstep);
      return tag;
    }

    // If time advance (TAG or PTAG) has already been granted for this tag
    // or a larger tag, then return immediately.
    if (lf_tag_compare(_fed.last_TAG, tag) >= 0) {
      LF_PRINT_DEBUG("Granted tag " PRINTF_TAG " because TAG or PTAG has been received.",
                     _fed.last_TAG.time - start_time, _fed.last_TAG.microstep);

      // In case a downstream federate needs the NET of this tag or has not received any DNET, send
      // NET.
      if (!_fed.received_any_DNET ||
          (lf_tag_compare(_fed.last_DNET, tag) < 0 && lf_tag_compare(_fed.last_DNET, _fed.last_sent_NET) >= 0)) {
        send_tag(MSG_TYPE_NEXT_EVENT_TAG, tag, false);
        _fed.last_sent_NET = tag;
        _fed.last_skipped_NET = NEVER_TAG;
        LF_PRINT_LOG("Sent a next event tag (NET) " PRINTF_TAG " to RTI based on the last DNET " PRINTF_TAG ".",
                     tag.time - start_time, tag.microstep, _fed.last_DNET.time - start_time, _fed.last_DNET.microstep);
      } else {
        _fed.last_skipped_NET = tag;
        LF_PRINT_LOG("Skip sending a next event tag (NET) " PRINTF_TAG " to RTI based on the last DNET " PRINTF_TAG
                     " and the last sent NET" PRINTF_TAG ".",
                     tag.time - start_time, tag.microstep, _fed.last_DNET.time - start_time, _fed.last_DNET.microstep,
                     _fed.last_sent_NET.time - start_time, _fed.last_sent_NET.microstep);
      }
      return _fed.last_TAG;
    }

    // Copy the tag because bounded_NET() may modify it.
    tag_t original_tag = tag;

    // A NET sent by this function is a promise that, absent
    // inputs from another federate, this federate will not produce events
    // earlier than t. But if there are downstream federates and there is
    // a physical action (not counting receivers from upstream federates),
    // then we can only promise up to current physical time (plus the minimum
    // of all minimum delays on the physical actions).
    // If wait_for_reply is false, leave the tag alone.
    bool tag_bounded_by_physical_time = wait_for_reply ? bounded_NET(&tag) : false;

    // What we do next depends on whether the NET has been bounded by
    // physical time or by an event on the event queue.
    if (!tag_bounded_by_physical_time) {
      // This if statement does not fall through but rather returns.
      // NET is not bounded by physical time or has no downstream federates.
      // Normal case.
      if (lf_tag_compare(_fed.last_DNET, tag) < 0 || (_fed.has_upstream && lf_tag_compare(_fed.last_TAG, tag) < 0)) {
        send_tag(MSG_TYPE_NEXT_EVENT_TAG, tag, false);
        _fed.last_sent_NET = tag;
        _fed.last_skipped_NET = NEVER_TAG;
        LF_PRINT_LOG("Sent next event tag (NET) " PRINTF_TAG " to RTI.", tag.time - start_time, tag.microstep);
      } else {
        _fed.last_skipped_NET = tag;
        LF_PRINT_LOG("Skip sending next event tag (NET) " PRINTF_TAG " to RTI.", tag.time - start_time, tag.microstep);
      }

      if (!wait_for_reply) {
        LF_PRINT_LOG("Not waiting for reply to NET.");
        return tag;
      }

      // If there are no upstream federates, return immediately, without
      // waiting for a reply. This federate does not need to wait for
      // any other federate.
      // NOTE: If fast execution is being used, it may be necessary to
      // throttle upstream federates.
      if (!_fed.has_upstream) {
        LF_PRINT_DEBUG("Not waiting for reply to NET " PRINTF_TAG " because I "
                       "have no upstream federates.",
                       tag.time - start_time, tag.microstep);
        return tag;
      }

      // Wait until a TAG is received from the RTI.
      while (true) {
        // Wait until either something changes on the event queue or
        // the RTI has responded with a TAG.
        LF_PRINT_DEBUG("Waiting for a TAG from the RTI with _fed.last_TAG= " PRINTF_TAG " and net=" PRINTF_TAG,
                       _fed.last_TAG.time - start_time, _fed.last_TAG.microstep, tag.time - start_time, tag.microstep);
        if (lf_cond_wait(&env->event_q_changed) != 0) {
          lf_print_error("Wait error.");
        }
        if (lf_rti_has_failed()) {
          return FOREVER_TAG;
        }
        // Check whether the new event on the event queue requires sending a new NET.
        tag_t next_tag = get_next_event_tag(env);
        if (lf_tag_compare(_fed.last_TAG, next_tag) >= 0 || lf_tag_compare(_fed.last_TAG, tag) >= 0) {
          return _fed.last_TAG;
        }
        // Only revise the outstanding NET if an *earlier* event appeared.
        // Port-absent (and other port-status) notifications also broadcast
        // event_q_changed, but they cannot insert events. If the event queue is
        // empty, get_next_event_tag() returns FOREVER (or the stop tag), and
        // replacing the NET we are waiting on with that later tag can prevent
        // the RTI from ever granting a PTAG/TAG for the original tag (e.g. a
        // ZDC peer blocked on MLAA while this federate waits to execute (0,0)).
        if (lf_tag_compare(next_tag, tag) < 0) {
          send_tag(MSG_TYPE_NEXT_EVENT_TAG, next_tag, false);
          _fed.last_sent_NET = next_tag;
          _fed.last_skipped_NET = NEVER_TAG;
          tag = next_tag;
          LF_PRINT_LOG("Sent next event tag (NET) " PRINTF_TAG " to RTI from loop.", next_tag.time - lf_time_start(),
                       next_tag.microstep);
        }
      }
    }

    if (tag.time != FOREVER) {
      // Create a dummy event that will force this federate to advance time and subsequently
      // enable progress for downstream federates. Increment the time by ADVANCE_MESSAGE_INTERVAL
      // to prevent too frequent dummy events.
      tag_t dummy_event_tag = (tag_t){.time = tag.time + ADVANCE_MESSAGE_INTERVAL, .microstep = tag.microstep};
      event_t* dummy = _lf_create_dummy_events(env, dummy_event_tag);
      pqueue_tag_insert(env->event_q, (pqueue_tag_element_t*)dummy);
    }

    LF_PRINT_DEBUG("Inserted a dummy event for logical time " PRINTF_TIME ".", tag.time - lf_time_start());

    if (!wait_for_reply) {
      LF_PRINT_LOG("Not waiting for physical time to advance further.");
      return tag;
    }

    // This federate should repeatedly advance its tag to ensure downstream federates can make
    // progress. Before advancing to the next tag, we need to wait some time so that we don't
    // overwhelm the network and the RTI. That amount of time will be no greater than
    // ADVANCE_MESSAGE_INTERVAL in the future.
    LF_PRINT_DEBUG("Waiting for physical time to elapse or an event on the event queue.");

    instant_t wait_until_time_ns = lf_time_physical() + ADVANCE_MESSAGE_INTERVAL;

    // Regardless of the ADVANCE_MESSAGE_INTERVAL, do not let this
    // wait exceed the time of the next tag.
    if (wait_until_time_ns > original_tag.time) {
      wait_until_time_ns = original_tag.time;
    }

    lf_clock_cond_timedwait(&env->event_q_changed, wait_until_time_ns);

    LF_PRINT_DEBUG("Wait finished or interrupted.");

    // Either the timeout expired or the wait was interrupted by an event being
    // put onto the event queue. In either case, we can just loop around.
    // The next iteration will determine whether another
    // NET should be sent or not.
    tag = get_next_event_tag(env);
  }
}

void lf_send_port_absent_to_federate(environment_t* env, interval_t additional_delay, unsigned short port_ID,
                                     unsigned short fed_ID) {
  assert(env != GLOBAL_ENVIRONMENT);

  // Construct the message
  size_t message_length = 1 + sizeof(port_ID) + sizeof(fed_ID) + sizeof(instant_t) + sizeof(microstep_t);
  unsigned char buffer[message_length];

  // Apply the additional delay to the current tag and use that as the intended
  // tag of the outgoing message. Note that if there is delay on the connection,
  // then we cannot promise no message with tag = current_tag + delay because a
  // subsequent reaction might produce such a message. But we can promise no
  // message with a tag strictly less than current_tag + delay.
  tag_t current_message_intended_tag = lf_delay_strict(env->current_tag, additional_delay);

  LF_PRINT_LOG("Sending port "
               "absent for tag " PRINTF_TAG " for port %d to federate %d.",
               current_message_intended_tag.time - start_time, current_message_intended_tag.microstep, port_ID, fed_ID);

  buffer[0] = MSG_TYPE_PORT_ABSENT;
  encode_uint16(port_ID, &(buffer[1]));
  encode_uint16(fed_ID, &(buffer[1 + sizeof(port_ID)]));
  encode_tag(&(buffer[1 + sizeof(port_ID) + sizeof(fed_ID)]), current_message_intended_tag);

  LF_MUTEX_LOCK(&lf_outbound_net_mutex);

#ifdef FEDERATED_CENTRALIZED
  // Send the absent message through the RTI
  net_abstraction_t net = _fed.net_to_RTI;
  if (net == NULL) {
    if (!_lf_termination_executed) {
      lf_print_warning("Network connection to RTI %hu is closed. Dropping the message.", fed_ID);
    }
    LF_MUTEX_UNLOCK(&lf_outbound_net_mutex);
    return;
  }
  tracepoint_federate_to_rti(send_PORT_ABS, _lf_my_fed_id, &current_message_intended_tag);
  if (lf_rti_has_failed()) {
    LF_MUTEX_UNLOCK(&lf_outbound_net_mutex);
    return;
  }
#else
  // Send the absent message directly to the federate
  net_abstraction_t net = _fed.net_for_outbound_p2p_connections[fed_ID];
  if (net == NULL) {
    if (!_lf_termination_executed) {
      lf_print_warning("Network connection to federate %hu is closed. Dropping the message.", fed_ID);
    }
    LF_MUTEX_UNLOCK(&lf_outbound_net_mutex);
    return;
  }
  tracepoint_federate_to_federate(send_PORT_ABS, _lf_my_fed_id, fed_ID, &current_message_intended_tag);
#endif

  int result = write_to_net_close_on_error(net, message_length, buffer);
  LF_MUTEX_UNLOCK(&lf_outbound_net_mutex);

  if (result != 0) {
    // Write failed. Response depends on whether coordination is centralized.
    if (net == _fed.net_to_RTI) {
      // The listener shuts the federate down. Do not call exit() from this thread.
      lf_print_error("Failed to send port absent message for port %hu to federate %hu.", port_ID, fed_ID);
      lf_atomic_bool_compare_and_swap(&_fed.rti_failed, 0, 1);
    } else {
      // Decentralized coordination. This is not a critical error.
      lf_print_warning("Failed to send port absent message for port %hu to federate %hu.", port_ID, fed_ID);
    }
  }
}

#ifdef FEDERATED_DECENTRALIZED
// Only decentralized coordination sends idle notices. Centralized builds enable
// -Werror=unused-function, so this helper must not be compiled there.
static void lf_send_port_idle_message(environment_t* env, unsigned short port_ID, unsigned short fed_ID,
                                      tag_t completed) {
  (void)env;
  size_t message_length = 1 + sizeof(port_ID) + sizeof(fed_ID) + sizeof(instant_t) + sizeof(microstep_t);
  unsigned char buffer[message_length];

  LF_PRINT_LOG("Sending idle notice for port %d to federate %d, completed tag " PRINTF_TAG ".", port_ID, fed_ID,
               completed.time - start_time, completed.microstep);

  buffer[0] = MSG_TYPE_PORT_IDLE;
  encode_uint16(port_ID, &(buffer[1]));
  encode_uint16(fed_ID, &(buffer[1 + sizeof(port_ID)]));
  encode_tag(&(buffer[1 + sizeof(port_ID) + sizeof(fed_ID)]), completed);

  LF_MUTEX_LOCK(&lf_outbound_net_mutex);
  net_abstraction_t net = _fed.net_for_outbound_p2p_connections[fed_ID];
  if (net == NULL) {
    if (!_lf_termination_executed) {
      lf_print_warning("Network connection to federate %hu is closed. Dropping idle notice.", fed_ID);
    }
    LF_MUTEX_UNLOCK(&lf_outbound_net_mutex);
    return;
  }
  tracepoint_federate_to_federate(send_PORT_ABS, _lf_my_fed_id, fed_ID, &completed);
  int result = write_to_net_close_on_error(net, message_length, buffer);
  LF_MUTEX_UNLOCK(&lf_outbound_net_mutex);
  if (result != 0) {
    lf_print_warning("Failed to send idle notice for port %hu to federate %hu.", port_ID, fed_ID);
  }
}
#endif // FEDERATED_DECENTRALIZED

void lf_send_idle_absent_if_quiescent(environment_t* env, unsigned short port_ID, unsigned short fed_ID) {
#ifdef FEDERATED_DECENTRALIZED
  assert(env != GLOBAL_ENVIRONMENT);
  // Future local events may still produce an output. A finite stop tag likewise
  // still has a shutdown tag to execute. Only a forever next tag means this
  // federate will not send again until a network input arrives.
  LF_MUTEX_LOCK(&env->mutex);
  tag_t next = get_next_event_tag(env);
  tag_t completed = env->current_tag;
  LF_MUTEX_UNLOCK(&env->mutex);
  if (next.time != FOREVER) {
    return;
  }
  lf_send_port_idle_message(env, port_ID, fed_ID, completed);
#else
  (void)env;
  (void)port_ID;
  (void)fed_ID;
#endif // FEDERATED_DECENTRALIZED
}

int lf_send_stop_request_to_rti(tag_t stop_tag) {

  // Send a stop request with the specified tag to the RTI
  unsigned char buffer[MSG_TYPE_STOP_REQUEST_LENGTH];
  // Stop at the next microstep
  stop_tag.microstep++;
  ENCODE_STOP_REQUEST(buffer, stop_tag.time, stop_tag.microstep);

  LF_MUTEX_LOCK(&lf_outbound_net_mutex);
  // Do not send a stop request if a stop request has been previously received from the RTI.
  if (!_fed.received_stop_request_from_rti) {
    LF_PRINT_LOG("Sending to RTI a MSG_TYPE_STOP_REQUEST message with tag " PRINTF_TAG ".", stop_tag.time - start_time,
                 stop_tag.microstep);

    if (_fed.net_to_RTI == NULL || lf_rti_has_failed()) {
      lf_print_warning("RTI is no longer connected. Dropping message.");
      LF_MUTEX_UNLOCK(&lf_outbound_net_mutex);
      return -1;
    }
    // Trace the event when tracing is enabled
    tracepoint_federate_to_rti(send_STOP_REQ, _lf_my_fed_id, &stop_tag);

    int failed = write_to_net_close_on_error(_fed.net_to_RTI, MSG_TYPE_STOP_REQUEST_LENGTH, buffer);
    if (failed) {
      LF_MUTEX_UNLOCK(&lf_outbound_net_mutex);
      lf_print_error("Failed to send stop time " PRINTF_TIME " to the RTI.", stop_tag.time - start_time);
      lf_atomic_bool_compare_and_swap(&_fed.rti_failed, 0, 1);
      return -1;
    }

    // Treat this sending  as equivalent to having received a stop request from the RTI.
    _fed.received_stop_request_from_rti = true;
    LF_MUTEX_UNLOCK(&lf_outbound_net_mutex);
    return 0;
  } else {
    LF_MUTEX_UNLOCK(&lf_outbound_net_mutex);
    return 1;
  }
}

int lf_send_tagged_message(environment_t* env, interval_t additional_delay, int message_type, unsigned short port,
                           unsigned short federate, const char* next_destination_str, size_t length,
                           unsigned char* message) {
  assert(env != GLOBAL_ENVIRONMENT);

  size_t header_length =
      1 + sizeof(uint16_t) + sizeof(uint16_t) + sizeof(uint32_t) + sizeof(instant_t) + sizeof(microstep_t);
  unsigned char header_buffer[header_length];

  if (message_type != MSG_TYPE_TAGGED_MESSAGE && message_type != MSG_TYPE_P2P_TAGGED_MESSAGE) {
    lf_print_error("lf_send_message: Unsupported message type (%d).", message_type);
    return -1;
  }

  // Apply the additional delay to the current tag and use that as the intended
  // tag of the outgoing message.
  tag_t current_message_intended_tag = lf_delay_tag(env->current_tag, additional_delay);

  if (lf_is_tag_after_stop_tag(env, current_message_intended_tag)) {
    // Message tag is past the timeout time (the stop time) so it should not be sent.
    LF_PRINT_LOG("Dropping message because it will be after the timeout time.");
    return -1;
  }

#ifdef FEDERATED_DECENTRALIZED
  // Do this before taking the outbound mutex. A same-tag send can wake the
  // destination, so an idle notice it sent earlier must not hide its reply.
  if (message_type == MSG_TYPE_P2P_TAGGED_MESSAGE &&
      lf_tag_compare(current_message_intended_tag, env->current_tag) == 0) {
    invalidate_upstream_idle_on_send(env, federate, current_message_intended_tag);
  }
#endif

  size_t buffer_head = 0;
  // First byte is the message type.
  header_buffer[buffer_head] = (unsigned char)message_type;
  buffer_head += sizeof(unsigned char);
  // Next two bytes identify the destination port.
  // NOTE: Send messages little endian, not big endian.
  encode_uint16(port, &(header_buffer[buffer_head]));
  buffer_head += sizeof(uint16_t);

  // Next two bytes identify the destination federate.
  encode_uint16(federate, &(header_buffer[buffer_head]));
  buffer_head += sizeof(uint16_t);

  // The next four bytes are the message length.
  encode_uint32((uint32_t)length, &(header_buffer[buffer_head]));
  buffer_head += sizeof(uint32_t);

  // Next 8 + 4 will be the tag (timestamp, microstep)
  encode_tag(&(header_buffer[buffer_head]), current_message_intended_tag);

  LF_PRINT_LOG("Sending message with tag " PRINTF_TAG " to %s.", current_message_intended_tag.time - start_time,
               current_message_intended_tag.microstep, next_destination_str);

  // Use a mutex lock to prevent multiple threads from simultaneously sending.
  LF_MUTEX_LOCK(&lf_outbound_net_mutex);

#ifdef FEDERATED_DECENTRALIZED
  // If the destination is a transient federate, check whether it is connected and has started yet.
  // This must be done while holding the mutex.
  // If it is and its net_abs is shut, or the transient did not start yet, drop the message.
  if (lf_tag_compare(_fed.downstream_p2p_joined_tag[federate], NEVER_TAG) > 0) {
    // Downstream is transient.
    if (_fed.net_for_outbound_p2p_connections[federate] == NULL) {
      lf_print_info("The destination transient federate %d is not connected. Dropping message at tag " PRINTF_TAG ".",
                    federate, env->current_tag.time - start_time, env->current_tag.microstep);
      LF_MUTEX_UNLOCK(&lf_outbound_net_mutex);
      return 0;
    } else if (lf_tag_compare(_fed.downstream_p2p_joined_tag[federate], current_message_intended_tag) > 0) {
      // The message is earlier than than the effective start tag of the destination.
      lf_print_info("The destination transient federate %d is connected but did not start yet. Dropping message with "
                    "intended tag " PRINTF_TAG ".",
                    federate, current_message_intended_tag.time - start_time, current_message_intended_tag.microstep);
      LF_MUTEX_UNLOCK(&lf_outbound_net_mutex);
      return 0;
    }
  }
#endif

  net_abstraction_t net;
  if (message_type == MSG_TYPE_P2P_TAGGED_MESSAGE) {
    net = _fed.net_for_outbound_p2p_connections[federate];
    tracepoint_federate_to_federate(send_P2P_TAGGED_MSG, _lf_my_fed_id, federate, &current_message_intended_tag);
  } else {
    net = _fed.net_to_RTI;
    tracepoint_federate_to_rti(send_TAGGED_MSG, _lf_my_fed_id, &current_message_intended_tag);
    if (lf_rti_has_failed()) {
      LF_MUTEX_UNLOCK(&lf_outbound_net_mutex);
      return 0;
    }
  }
  if (net == NULL) {
    if (!_lf_termination_executed) {
      lf_print_warning("Network connection to %s is closed. Dropping the message.", next_destination_str);
    }
    LF_MUTEX_UNLOCK(&lf_outbound_net_mutex);
    return -1;
  }

  if (lf_tag_compare(_fed.last_DNET, current_message_intended_tag) > 0) {
    _fed.last_DNET = current_message_intended_tag;
  }

  int result = write_to_net_close_on_error(net, header_length, header_buffer);
  if (result == 0) {
    // Header sent successfully. Send the body.
    result = write_to_net_close_on_error(net, length, message);
  }
  if (result != 0) {
    // Message did not send. Handling depends on message type.
    if (message_type == MSG_TYPE_P2P_TAGGED_MESSAGE) {
      lf_print_warning("Failed to send message to %s. Dropping the message.", next_destination_str);
    } else {
      // The listener shuts the federate down. Do not call exit() from this thread.
      lf_print_error("Failed to send message to %s. Connection lost to the RTI.", next_destination_str);
      lf_atomic_bool_compare_and_swap(&_fed.rti_failed, 0, 1);
    }
  }
  LF_MUTEX_UNLOCK(&lf_outbound_net_mutex);
  return result;
}

void lf_set_federation_id(const char* fid) { federation_metadata.federation_id = fid; }

#ifdef FEDERATED_DECENTRALIZED
void lf_spawn_staa_thread() { lf_thread_create(&_fed.staaSetter, update_ports_from_staa_offsets, NULL); }
#endif // FEDERATED_DECENTRALIZED

void lf_stall_advance_level_federation_locked(size_t level) {
  LF_PRINT_DEBUG("Waiting for MLAA %d to exceed level %zu.", max_level_allowed_to_advance, level);
  while (((int)level) >= max_level_allowed_to_advance) {
    lf_cond_wait(&lf_port_status_changed);
  };
  LF_PRINT_DEBUG("Exiting wait with MLAA %d and level %zu.", max_level_allowed_to_advance, level);
}

void lf_stall_advance_level_federation(environment_t* env, size_t level) {
  // If this is not the top-level environment, then we should not do anything here.
  environment_t* top_level_env;
  _lf_get_environments(&top_level_env);
  if (env == top_level_env) {
    LF_MUTEX_LOCK(&env->mutex);
    lf_stall_advance_level_federation_locked(level);
    LF_MUTEX_UNLOCK(&env->mutex);
  }
}

void lf_synchronize_with_other_federates(void) {

  environment_t* top_level_env;
  _lf_get_environments(&top_level_env);
  LF_COND_INIT(&lf_port_status_changed, &top_level_env->mutex);

  LF_PRINT_DEBUG("Synchronizing with other federates.");

  // Reset the start time to the coordinated start time for all federates.
  // Note that this does not grant execution to this federate.
  tag_t suggested_start_tag = {.time = lf_time_physical(), .microstep = 0u};
#ifdef FEDERATED_DECENTRALIZED
  if (_fed.is_transient) {
    if (temp_effective_start_tag.time >= suggested_start_tag.time) {
      suggested_start_tag = temp_effective_start_tag;
      suggested_start_tag.microstep++;
    }
  }
#endif
  start_time = get_start_time_from_rti(suggested_start_tag);

  lf_print_info("Starting timestamp is: " PRINTF_TIME " and effective start tag is: " PRINTF_TAG ".", lf_time_start(),
                effective_start_tag.time - lf_time_start(), effective_start_tag.microstep);

  lf_tracing_set_start_time(start_time);

  // Start a thread to listen for incoming messages from the RTI.
  // @note Up until this point, the federate has been listening for messages
  //  from the RTI in a sequential manner in the main thread. From now on, a
  //  separate thread is created to allow for asynchronous communication.
  lf_thread_create(&_fed.RTI_net_listener, listen_to_rti_net, NULL);
  lf_thread_t thread_id;
  if (create_clock_sync_thread(&thread_id)) {
    lf_print_warning("Failed to create thread to handle clock synchronization.");
  }
}

bool lf_update_max_level(tag_t tag, bool is_provisional) {
  // This always needs the top-level environment, which will be env[0].
  environment_t* env;
  _lf_get_environments(&env);
  int prev_max_level_allowed_to_advance = max_level_allowed_to_advance;
  max_level_allowed_to_advance = INT_MAX;
#ifdef FEDERATED_DECENTRALIZED
  (void)tag;
  (void)is_provisional;
  size_t action_table_size = _lf_action_table_size;
  lf_action_base_t** action_table = _lf_action_table;
#else
  // Note that the following test is never true for decentralized coordination,
  // where tag always is NEVER_TAG.
  if ((lf_tag_compare(env->current_tag, tag) < 0) || (lf_tag_compare(env->current_tag, tag) == 0 && !is_provisional)) {
    LF_PRINT_DEBUG("Updated MLAA to %d at time " PRINTF_TIME ".", max_level_allowed_to_advance,
                   lf_time_logical_elapsed(env));
    // Safe to complete the current tag
    return (prev_max_level_allowed_to_advance != max_level_allowed_to_advance);
  }

  size_t action_table_size = _lf_zero_delay_cycle_action_table_size;
  lf_action_base_t** action_table = _lf_zero_delay_cycle_action_table;
#endif // FEDERATED_DECENTRALIZED
  for (size_t i = 0; i < action_table_size; i++) {
    lf_action_base_t* input_port_action = action_table[i];
#ifdef FEDERATED_DECENTRALIZED
    // In decentralized execution, if the current_tag is close enough to the
    // start tag and there is a large enough delay on an incoming
    // connection, then there is no need to block progress waiting for this
    // port status.  This is irrelevant for centralized because blocking only
    // occurs on zero-delay cycles.
    if ((_lf_action_delay_table[i] == 0 && env->current_tag.time == start_time && env->current_tag.microstep == 0) ||
        (_lf_action_delay_table[i] > 0 &&
         lf_tag_compare(env->current_tag, lf_delay_strict((tag_t){.time = start_time, .microstep = 0},
                                                          _lf_action_delay_table[i])) <= 0)) {
      continue;
    }
#else
    // For centralized coordination, if there is an upstream transient federate that is not
    // connected, then we don't want to block on its action.
    if (_lf_zero_delay_cycle_upstream_disconnected[i]) {
      // Mark the action known up to and including the current tag. It is absent.
      update_last_known_status_on_action(env, input_port_action, env->current_tag);
    }
#endif // FEDERATED_DECENTRALIZED
    // If the current tag is greater than the last known status tag of the input port,
    // and the input port is not physical, then block on that port by ensuring
    // the MLAA is no greater than the level of that port.
    // For centralized coordination, this is applied only to input ports coming from
    // federates that are in a ZDC.  For decentralized coordination, this is applied
    // to all input ports.
    // An upstream that has sent MSG_TYPE_PORT_IDLE will not produce another output
    // until it receives a network input, so that port must not block. Reactions
    // ordered before a same-tag send to that upstream correctly observe absence;
    // the send clears the flag and later levels wait for a possible reply.
    if (input_port_action->trigger->upstream_idle) {
      if (lf_tag_compare(env->current_tag, input_port_action->trigger->last_known_status_tag) > 0 &&
          !input_port_action->trigger->is_physical && input_port_action->trigger->status == unknown) {
        input_port_action->trigger->status = absent;
      }
    } else if (lf_tag_compare(env->current_tag, input_port_action->trigger->last_known_status_tag) > 0 &&
               !input_port_action->trigger->is_physical) {
      max_level_allowed_to_advance =
          LF_MIN(max_level_allowed_to_advance, ((int)LF_LEVEL(input_port_action->trigger->reactions[0]->index)));
    }
  }
  LF_PRINT_DEBUG("Updated MLAA to %d at time " PRINTF_TIME ".", max_level_allowed_to_advance,
                 lf_time_logical_elapsed(env));
  return (prev_max_level_allowed_to_advance != max_level_allowed_to_advance);
}

bool lf_rti_has_failed(void) {
  // Compare-and-swap of 0 with 0 is an atomic load: the value is unchanged,
  // and the call returns the value previously in memory.
  return lf_atomic_val_compare_and_swap(&_fed.rti_failed, 0, 0) != 0;
}

void lf_stop() {
  environment_t* env;
  int num_env = _lf_get_environments(&env);

  for (int i = 0; i < num_env; i++) {
    LF_MUTEX_LOCK(&env[i].mutex);

    tag_t new_stop_tag;
    new_stop_tag.time = env[i].current_tag.time;
    new_stop_tag.microstep = env[i].current_tag.microstep + 1;

    lf_set_stop_tag(&env[i], new_stop_tag);

    LF_PRINT_LOG("Setting the stop tag of env %d to " PRINTF_TAG ".", i, env[i].stop_tag.time - start_time,
                 env[i].stop_tag.microstep);

    if (env[i].barrier.requestors)
      _lf_decrement_tag_barrier_locked(&env[i]);
    lf_cond_broadcast(&env[i].event_q_changed);
    LF_MUTEX_UNLOCK(&env[i].mutex);
  }
  LF_PRINT_LOG("Federate is stopping.");
}

const char* lf_get_federation_id() { return federation_metadata.federation_id; }

#ifdef FEDERATED_DECENTRALIZED
instant_t lf_wait_until_time(tag_t tag) {
  instant_t result = tag.time; // Default.

  // Do not add the STA if the tag is the starting tag.
  if (tag.time != start_time || tag.microstep != 0u) {

    // Apply the STA to the logical time, but only if at least one network input port is not known
    // up to this tag. Subtract one microstep because it is sufficient to commit to a tag if the
    // input ports are known up to one microstep earlier.
    if (tag.microstep > 0) {
      tag.microstep--;
    } else {
      tag.microstep = UINT_MAX;
      tag.time -= 1;
    }

    if (!inputs_known_to(tag)) {
      result = lf_time_add(result, lf_fed_STA_offset);
    }
  }
  return result;
}
#endif // FEDERATED_DECENTRALIZED

#endif // FEDERATED
