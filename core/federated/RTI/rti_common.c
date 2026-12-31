/**
 * @file
 * @author Edward A. Lee
 * @author Soroush Bateni
 * @author Erling Jellum
 * @author Chadlia Jerad
 *
 * @brief Common code for the RTI.
 */
#if defined STANDALONE_RTI || defined LF_ENCLAVES
#include "rti_common.h"
#if defined STANDALONE_RTI
#include "rti_remote.h"
#endif

/**
 * Local reference to rti_common_t instance.
 */
static rti_common_t* rti_common = NULL;

// Global variables defined in tag.c:
extern instant_t start_time;

void initialize_rti_common(rti_common_t* _rti_common) {
  rti_common = _rti_common;
  rti_common->min_delays = NULL;
  rti_common->max_stop_tag = NEVER_TAG;
  rti_common->number_of_scheduling_nodes = 0;
  rti_common->num_scheduling_nodes_handling_stop = 0;
  rti_common->has_transients = false;
}

// FIXME: Should scheduling_nodes tracing use the same mechanism as federates?
//        It needs to account a federate having itself a number of scheduling_nodes.
//        Currently, all calls to tracepoint_from_federate() and
//        tracepoint_to_federate() are in rti_lib.c

#define IS_IN_ZERO_DELAY_CYCLE 1
#define IS_IN_CYCLE 2

void invalidate_min_delays() {
  if (rti_common->min_delays != NULL) {
    uint16_t n = rti_common->number_of_scheduling_nodes;
    for (uint16_t i = 0; i < n; i++) {
      scheduling_node_t* node = rti_common->scheduling_nodes[i];
      node->flags = 0; // All flags cleared because they get set lazily.
    }
    free(rti_common->min_delays);
    rti_common->min_delays = NULL;
  }
}

void initialize_scheduling_node(scheduling_node_t* e, uint16_t id) {
  e->id = id;
  e->completed = NEVER_TAG;
  e->last_granted = NEVER_TAG;
  e->last_provisionally_granted = NEVER_TAG;
  e->next_event = NEVER_TAG;
  e->last_DNET = NEVER_TAG;
  e->state = NOT_CONNECTED;
  e->immediate_upstreams = NULL;
  e->immediate_upstream_delays = NULL;
  e->num_immediate_upstreams = 0;
  e->immediate_downstreams = NULL;
  e->num_immediate_downstreams = 0;
  e->mode = REALTIME;
  e->flags = 0;
}

void _logical_tag_complete(scheduling_node_t* enclave, tag_t completed) {
  // FIXME: Consolidate this message with NET to get NMR (Next Message Request).
  // Careful with handling startup and shutdown.
  LF_MUTEX_LOCK(rti_common->mutex);

  enclave->completed = completed;

  LF_PRINT_LOG("RTI received from federate/enclave %d the latest tag confirmed (LTC) " PRINTF_TAG ".", enclave->id,
               enclave->completed.time - start_time, enclave->completed.microstep);

  // Check downstream scheduling_nodes to see whether they should now be granted a TAG.
  for (int i = 0; i < enclave->num_immediate_downstreams; i++) {
    scheduling_node_t* downstream = rti_common->scheduling_nodes[enclave->immediate_downstreams[i]];
    // Notify downstream enclave if appropriate.
    notify_advance_grant_if_safe(downstream);
    // Notify scheduling_nodes downstream of downstream if appropriate.
    notify_downstream_advance_grant_if_safe(downstream);
  }

  LF_MUTEX_UNLOCK(rti_common->mutex);
}

tag_t earliest_future_incoming_message_tag(scheduling_node_t* e) {
  // First, we need to find the shortest path (minimum delay) path to each upstream node
  // and then find the minimum of the node's recorded NET plus the minimum path delay.
  // Update the shortest paths, if necessary.
  update_min_delays();

  // Next, find the tag of the earliest possible incoming message from upstream enclaves or
  // federates, which will be the smallest upstream NET plus the least delay.
  // This could be NEVER_TAG if the RTI has not seen a NET from some upstream node.
  tag_t t_d = FOREVER_TAG;
  int n = rti_common->number_of_scheduling_nodes;
  for (int i = 0; i < n; i++) {
    if (lf_tag_compare(rti_common->min_delays[i * n + e->id], FOREVER_TAG) != 0) {
      // Node i is upstream of e with min delay rti_common->min_delays[i * n + e->id]
      scheduling_node_t* upstream = rti_common->scheduling_nodes[i];
      if (upstream->state == NOT_CONNECTED)
        continue;
      // If we haven't heard from the upstream node, then assume it can send an event at the start time.
      if (lf_tag_compare(upstream->next_event, NEVER_TAG) == 0) {
        tag_t start_tag = {.time = start_time, .microstep = 0};
        upstream->next_event = start_tag;
      }
      // The min_delay here is a tag_t, not an interval_t because it may account for more than
      // one connection. No delay at all is represented by (0,0). A delay of 0 is represented
      // by (0,1). If the time part of the delay is greater than 0, then we want to ignore
      // the microstep in upstream->next_event because that microstep will have been lost.
      // Otherwise, we want preserve it and add to it. This is handled by lf_tag_add().
      tag_t earliest_tag_from_upstream = lf_tag_add(upstream->next_event, rti_common->min_delays[i * n + e->id]);

      /* Following debug message is too verbose for normal use:
      LF_PRINT_DEBUG("RTI: Earliest next event upstream of fed/encl %d at fed/encl %d has tag " PRINTF_TAG ".",
              e->id,
              upstream->id,
              earliest_tag_from_upstream.time - start_time, earliest_tag_from_upstream.microstep);
      */
      if (lf_tag_compare(earliest_tag_from_upstream, t_d) < 0) {
        t_d = earliest_tag_from_upstream;
      }
    }
  }
  return t_d;
}

tag_t eimt_strict(scheduling_node_t* e) {
  // Find the tag of the earliest possible incoming message from immediately upstream
  // enclaves or federates that are not part of a zero-delay cycle.
  // This will be the smallest upstream NET plus the least delay.
  // This could be NEVER_TAG if the RTI has not seen a NET from some upstream node.
  tag_t t_d = FOREVER_TAG;
  for (int i = 0; i < e->num_immediate_upstreams; i++) {
    scheduling_node_t* upstream = rti_common->scheduling_nodes[e->immediate_upstreams[i]];
    // Skip this node if it is part of a zero-delay cycle.
    if (is_in_zero_delay_cycle(upstream))
      continue;
    // If we haven't heard from the upstream node, then assume it can send an event at the start time.
    if (lf_tag_compare(upstream->next_event, NEVER_TAG) == 0) {
      tag_t start_tag = {.time = start_time, .microstep = 0};
      upstream->next_event = start_tag;
    }
    // Need to consider nodes that are upstream of the upstream node because those
    // nodes may send messages to the upstream node.
    tag_t earliest = earliest_future_incoming_message_tag(upstream);
    // If the next event of the upstream node is earlier, then use that.
    if (lf_tag_compare(upstream->next_event, earliest) < 0) {
      earliest = upstream->next_event;
    }
    tag_t earliest_tag_from_upstream = lf_delay_tag(earliest, e->immediate_upstream_delays[i]);
    LF_PRINT_DEBUG("RTI: Strict EIMT of fed/encl %d at fed/encl %d has tag " PRINTF_TAG ".", e->id, upstream->id,
                   earliest_tag_from_upstream.time - start_time, earliest_tag_from_upstream.microstep);
    if (lf_tag_compare(earliest_tag_from_upstream, t_d) < 0) {
      t_d = earliest_tag_from_upstream;
    }
  }
  return t_d;
}

tag_advance_grant_t tag_advance_grant_if_safe(scheduling_node_t* e) {
  tag_advance_grant_t result = {.tag = NEVER_TAG, .is_provisional = false};

  // Check how many upstream federates are connected
  int num_connected_upstream = 0;

  // Find the earliest LTC of upstream scheduling_nodes (M).
  tag_t min_upstream_completed = FOREVER_TAG;

  for (int j = 0; j < e->num_immediate_upstreams; j++) {
    scheduling_node_t* upstream = rti_common->scheduling_nodes[e->immediate_upstreams[j]];

    // Ignore this enclave/federate if it is not connected.
    if (upstream->state == NOT_CONNECTED)
      continue;
    num_connected_upstream++;

    // Adjust by the "after" delay.
    // Note that "no delay" is encoded as NEVER,
    // whereas one microstep delay is encoded as 0LL.
    tag_t candidate = lf_delay_strict(upstream->completed, e->immediate_upstream_delays[j]);

    if (lf_tag_compare(candidate, min_upstream_completed) < 0) {
      min_upstream_completed = candidate;
    }
  }
  if (lf_tag_compare(min_upstream_completed, NEVER_TAG) == 0) {
    LF_PRINT_LOG("RTI: Minimum upstream LTC for federate/enclave %d is NEVER (no LTC from connected upstreams).",
                 e->id);
  } else if (lf_tag_compare(min_upstream_completed, FOREVER_TAG) == 0) {
    LF_PRINT_LOG("RTI: Minimum upstream LTC for federate/enclave %d is FOREVER.", e->id);
  } else {
    LF_PRINT_LOG("RTI: Minimum upstream LTC for federate/enclave %d is " PRINTF_TAG "(adjusted by after delay).", e->id,
                 min_upstream_completed.time - start_time, min_upstream_completed.microstep);
  }

  if (num_connected_upstream == 0) {
    // None of the immediate upstream federates is currently connected.
    if (!rti_common->has_transients) {
      // With no transients, a disconnected upstream has resigned and can never send another
      // message. Grant a tag advance all the way to FOREVER so this node can complete and shut
      // down. Granting only e->next_event is not enough here: with the DNET optimization the
      // federate may have stopped sending NETs, leaving e->next_event stale (behind last_granted),
      // in which case the grant would be redundant and suppressed, stalling the federation at
      // shutdown.
      //
      // Do not grant FOREVER while this federate still has in-transit messages. Those messages
      // were forwarded before the upstream resigned, but the federate may not have processed
      // them yet. A FOREVER grant lets it jump to the stop tag and shut down, after which the
      // remaining inputs are lost. Wait until LTC clears the in-transit queue.
#if defined STANDALONE_RTI
      federate_info_t* fed = (federate_info_t*)e;
      if (fed->in_transit_message_tags != NULL && pqueue_tag_size(fed->in_transit_message_tags) > 0) {
        tag_t in_transit = pqueue_tag_peek_tag(fed->in_transit_message_tags);
        tag_t grant = e->next_event;
        if (lf_tag_compare(in_transit, grant) < 0) {
          grant = in_transit;
        }
        if (lf_tag_compare(grant, e->last_granted) > 0 && lf_tag_compare(grant, NEVER_TAG) != 0 &&
            lf_tag_compare(grant, FOREVER_TAG) != 0) {
          result.tag = grant;
        }
        return result;
      }
#endif
      result.tag = FOREVER_TAG;
      return result;
    }
    // With transients, a disconnected upstream may be a transient that later reconnects and sends
    // events, so we must not grant FOREVER (which would let this node terminate prematurely and
    // leave a rejoining transient with no downstream to receive its events). Granting this node's
    // own next event is safe: a rejoining transient is assigned an effective_start_tag strictly
    // greater than this node's last_granted (see the RTI join handler), so it can never send a
    // message at or before a tag we have already granted here.
    tag_t grant = e->next_event;
    // With the DNET optimization e->next_event may be stale (behind last_granted) because the
    // federate stopped sending NETs. During shutdown that stale value would make the grant
    // redundant and get suppressed, stalling this node one microstep short of the stop tag (the
    // same failure mode fixed above for the no-transient case). Once a stop tag has been
    // established (max_stop_tag != NEVER), advance at least to it so the node can terminate. This
    // is still bounded (never FOREVER while transients might rejoin) and safe for the same
    // effective_start_tag reason.
    if (lf_tag_compare(rti_common->max_stop_tag, NEVER_TAG) != 0 &&
        lf_tag_compare(grant, rti_common->max_stop_tag) < 0) {
      grant = rti_common->max_stop_tag;
    }
    if (lf_tag_compare(grant, FOREVER_TAG) != 0) {
      result.tag = grant;
      return result;
    }
  } else if (lf_tag_compare(min_upstream_completed, e->last_granted) > 0 &&
             lf_tag_compare(min_upstream_completed, e->next_event) >= 0 // The enclave has to advance its tag
  ) {
    result.tag = min_upstream_completed;
    return result;
  }

  // Can't make progress based only on upstream LTCs.
  // If all (transitive) upstream scheduling_nodes of the enclave
  // have earliest event tags such that the
  // enclave can now advance its tag, then send it a TAG message.
  // Find the tag of the earliest event that may be later received from an upstream enclave
  // or federate (which includes any after delays on the connections).
  tag_t t_d = earliest_future_incoming_message_tag(e);

  // Tighten EIMT using immediate upstreams: an upstream with NET=FOREVER (no local
  // events) may still forward messages from further upstream. The transitive NET
  // walk above usually captures that, but only while further upstreams remain
  // connected and reflected in min_delays. Using min(NET, EIMT) per immediate
  // upstream matches eimt_strict's bound (but includes ZDC nodes) and prevents
  // over-granting when an intermediate's NET is FOREVER.
  for (int j = 0; j < e->num_immediate_upstreams; j++) {
    scheduling_node_t* upstream = rti_common->scheduling_nodes[e->immediate_upstreams[j]];
    if (upstream->state == NOT_CONNECTED) {
      continue;
    }
    if (lf_tag_compare(upstream->next_event, NEVER_TAG) == 0) {
      tag_t start_tag = {.time = start_time, .microstep = 0};
      upstream->next_event = start_tag;
    }
    tag_t earliest = earliest_future_incoming_message_tag(upstream);
    if (lf_tag_compare(upstream->next_event, earliest) < 0) {
      earliest = upstream->next_event;
    }
    tag_t candidate = lf_delay_tag(earliest, e->immediate_upstream_delays[j]);
    if (lf_tag_compare(candidate, t_d) < 0) {
      t_d = candidate;
    }
  }

  // Non-ZDC version of the above. This is a tag that must be strictly greater than
  // that of the next granted PTAG.
  tag_t t_d_strict = eimt_strict(e);

  LF_PRINT_LOG("RTI: Earliest next event upstream of node %d has tag " PRINTF_TAG ".", e->id, t_d.time - start_time,
               t_d.microstep);

  // Given an EIMT (earliest incoming message tag) there are these possible scenarios:
  //  1) The EIMT is greater than the NET we want to advance to. Grant a TAG.
  //  2) The EIMT is equal to the NET and the strict EIMT is greater than the net
  //     and the federate is part of a zero-delay cycle (ZDC).  Grant a PTAG.
  //  3) Otherwise, grant nothing and wait for further updates.

  if (                                                           // Scenario (1) above
      lf_tag_compare(t_d, e->next_event) > 0                     // EIMT greater than NET
      && lf_tag_compare(e->next_event, NEVER_TAG) > 0            // NET is not NEVER_TAG
      && lf_tag_compare(t_d, e->last_provisionally_granted) >= 0 // The grant is not redundant
                                                                 // (equal is important to override any previous
                                                                 // PTAGs).
      && lf_tag_compare(t_d, e->last_granted) > 0                // The grant is not redundant.
  ) {
    // No upstream node can send events that will be received with a tag less than or equal to
    // e->next_event, so it is safe to send a TAG.
    LF_PRINT_LOG("RTI: Earliest upstream message time for fed/encl %d is " PRINTF_TAG
                 "(adjusted by after delay). Granting tag advance (TAG) for " PRINTF_TAG,
                 e->id, t_d.time - lf_time_start(), t_d.microstep, e->next_event.time - lf_time_start(),
                 e->next_event.microstep);
    result.tag = lf_tag_latest_earlier(t_d);
  } else if (                                                   // Scenario (2) above
      lf_tag_compare(t_d, e->next_event) == 0                   // EIMT equal to NET
      && is_in_zero_delay_cycle(e)                              // The node is part of a ZDC
      && lf_tag_compare(t_d_strict, e->next_event) > 0          // The strict EIMT is greater than the NET
      && lf_tag_compare(t_d, e->last_provisionally_granted) > 0 // The grant is not redundant
      && lf_tag_compare(t_d, e->last_granted) > 0               // The grant is not redundant.
  ) {
    // Some upstream node may send an event that has the same tag as this node's next event,
    // so we can only grant a PTAG.
    LF_PRINT_LOG("RTI: Earliest upstream message time for fed/encl %d is " PRINTF_TAG
                 " (adjusted by after delay). Granting provisional tag advance (PTAG) for " PRINTF_TAG,
                 e->id, t_d.time - start_time, t_d.microstep, e->next_event.time - lf_time_start(),
                 e->next_event.microstep);
    result.tag = e->next_event;
    result.is_provisional = true;
  }
  return result;
}

static void _notify_downstream_advance_grant_if_safe(scheduling_node_t* e, bool visited[]) {
  visited[e->id] = true;
  for (int i = 0; i < e->num_immediate_downstreams; i++) {
    scheduling_node_t* downstream = rti_common->scheduling_nodes[e->immediate_downstreams[i]];
    if (visited[downstream->id])
      continue;
    notify_advance_grant_if_safe(downstream);
    _notify_downstream_advance_grant_if_safe(downstream, visited);
  }
}

void notify_downstream_advance_grant_if_safe(scheduling_node_t* e) {
  bool* visited = (bool*)calloc(rti_common->number_of_scheduling_nodes, sizeof(bool)); // Initializes to 0.
  if (visited == NULL) {
    lf_print_error_and_exit("RTI: Out of memory allocating visited array.");
  }
  _notify_downstream_advance_grant_if_safe(e, visited);
  free(visited);
}

void update_scheduling_node_next_event_tag_locked(scheduling_node_t* e, tag_t next_event_tag) {
  e->next_event = next_event_tag;

  LF_PRINT_DEBUG("RTI: Updated the recorded next event tag for federate/enclave %d to " PRINTF_TAG, e->id,
                 next_event_tag.time - lf_time_start(), next_event_tag.microstep);

  // Check to see whether we can reply now with a tag advance grant.
  // If the enclave has no upstream scheduling_nodes, then it does not wait for
  // nor expect a reply. It just proceeds to advance time.
  if (e->num_immediate_upstreams > 0) {
    notify_advance_grant_if_safe(e);
  } else {
    // Even though there was no grant, mark the tag as if there was.
    e->last_granted = next_event_tag;
  }

  update_min_delays();
  // Check downstream scheduling_nodes to see whether they should now be granted a TAG.
  int n = rti_common->number_of_scheduling_nodes;
  for (int j = 0; j < n; j++) {
    if (lf_tag_compare(rti_common->min_delays[e->id * n + j], FOREVER_TAG) != 0) {
      // The node j is a downstream node of e.
      scheduling_node_t* downstream = rti_common->scheduling_nodes[j];
      notify_advance_grant_if_safe(downstream);
    }
  }

  if (!rti_common->dnet_disabled) {
    // Send DNET to the node e's upstream federates if needed
    for (int i = 0; i < n; i++) {
      if (lf_tag_compare(rti_common->min_delays[i * n + e->id], FOREVER_TAG) != 0 && i != e->id) {
        // The node i is an upstream node of e.
        scheduling_node_t* upstream = rti_common->scheduling_nodes[i];
        tag_t dnet = downstream_next_event_tag(upstream, e->id);
        if (lf_tag_compare(upstream->last_DNET, dnet) != 0 && lf_tag_compare(upstream->next_event, dnet) <= 0) {
          notify_downstream_next_event_tag(upstream, dnet);
        }
      }
    }
  }
}

void notify_advance_grant_if_safe(scheduling_node_t* e) {
  tag_advance_grant_t grant = tag_advance_grant_if_safe(e);
  if (lf_tag_compare(grant.tag, NEVER_TAG) != 0) {
    if (grant.is_provisional) {
      notify_provisional_tag_advance_grant(e, grant.tag);
    } else {
      notify_tag_advance_grant(e, grant.tag);
    }
  }
}

// Local function used recursively to find minimum delays upstream.
// Return in count the number of non-FOREVER_TAG entries in path_delays[].
static void _update_min_delays_upstream(scheduling_node_t* end, scheduling_node_t* intermediate, tag_t path_delays[],
                                        size_t* count) {
  // On first call, intermediate will be NULL, so the path delay is initialized to zero.
  tag_t delay_from_intermediate_so_far = ZERO_TAG;
  if (intermediate == NULL) {
    intermediate = end;
  } else {
    // Not the first call, so intermediate is upstream of end.
    delay_from_intermediate_so_far = path_delays[intermediate->id];
  }
  if (intermediate->state == NOT_CONNECTED) {
    // Enclave or federate is not connected.
    // No point in checking upstream scheduling_nodes.
    return;
  }
  // Check nodes upstream of intermediate (or end on first call).
  // NOTE: It would be better to iterate through these sorted by minimum delay,
  // but for most programs, the gain might be negligible since there are relatively few
  // upstream nodes.
  for (int i = 0; i < intermediate->num_immediate_upstreams; i++) {
    // Add connection delay to path delay so far. Because tag addition is not commutative,
    // the calculation order should be carefully handled. Specifically, we should calculate
    // intermediate->upstream_delay[i] + delay_from_intermediate_so_far,
    // NOT delay_from_intermediate_so_far + intermediate->upstream_delay[i].
    // Before calculating path delay, convert intermediate->upstream_delay[i] to a tag
    // cause there is no function that adds a tag to an interval.
    tag_t connection_delay = lf_delay_tag(ZERO_TAG, intermediate->immediate_upstream_delays[i]);
    tag_t path_delay = lf_tag_add(connection_delay, delay_from_intermediate_so_far);
    // If the path delay is less than the so-far recorded path delay from upstream, update upstream.
    if (lf_tag_compare(path_delay, path_delays[intermediate->immediate_upstreams[i]]) < 0) {
      if (path_delays[intermediate->immediate_upstreams[i]].time == FOREVER) {
        // Found a finite path.
        *count = *count + 1;
      }
      path_delays[intermediate->immediate_upstreams[i]] = path_delay;
      // Since the path delay to upstream has changed, recursively update those upstream of it.
      // Do not do this, however, if the upstream node is the end node because this means we have
      // completed a cycle.
      if (end->id != intermediate->immediate_upstreams[i]) {
        _update_min_delays_upstream(end, rti_common->scheduling_nodes[intermediate->immediate_upstreams[i]],
                                    path_delays, count);
      } else {
        // Found a cycle.
        end->flags = end->flags | IS_IN_CYCLE;
        // Is it a zero-delay cycle?
        if (lf_tag_compare(path_delay, ZERO_TAG) == 0 && intermediate->immediate_upstream_delays[i] < 0) {
          end->flags = end->flags | IS_IN_ZERO_DELAY_CYCLE;
        } else {
          // Clear the flag.
          end->flags = end->flags & ~IS_IN_ZERO_DELAY_CYCLE;
        }
      }
    }
  }
}

void update_min_delays() {
  int n = rti_common->number_of_scheduling_nodes;
  // Check whether cached result is valid.
  if (rti_common->min_delays == NULL) {
    // Allocate memory for the array of min_delays.
    rti_common->min_delays = (tag_t*)calloc((n * n), sizeof(tag_t));

    for (int j = 0; j < n; j++) {
      // This is not Dijkstra's algorithm, but rather one optimized for sparse upstream nodes.
      // There must be a name for this algorithm.

      scheduling_node_t* node = rti_common->scheduling_nodes[j];
      // Array of results on the stack:
      tag_t* path_delays = (tag_t*)calloc(n, sizeof(tag_t));
      // This will be the number of non-FOREVER entries put into path_delays.
      size_t count = 0;

      for (int i = 0; i < n; i++) {
        path_delays[i] = FOREVER_TAG;
      }
      _update_min_delays_upstream(node, NULL, path_delays, &count);

      // Put the results onto the matrix.
      LF_PRINT_DEBUG("++++ Node %hu is in ZDC: %d", node->id, is_in_zero_delay_cycle(node));
      for (int i = 0; i < n; i++) {
        rti_common->min_delays[i * n + j] = path_delays[i];
        // The following might be useful for debugging, but N^2 debug statements are a problem with large benchmarks, so
        // this is commented out.
        /*
        if (lf_tag_compare(path_delays[i], FOREVER_TAG) < 0) {
          // Node i is upstream.
          LF_PRINT_DEBUG("++++    Node %hu is upstream with delay " PRINTF_TAG, i, path_delays[i].time,
                         path_delays[i].microstep);
        }
        */
      }
      free(path_delays);
    }
  }
}

tag_t get_dnet_candidate(tag_t next_event_tag, tag_t minimum_delay) {
  // (A.t, A.m) - (B.t - B.m)
  // B cannot be NEVER_TAG as (0, 0) denotes no delay.
  // Also, we assume B is not FOREVER_TAG because FOREVER_TAG delay means that there is no connection.
  // 1) If A.t = NEVER, return NEVER.
  // 2) If A.t = FOREVER, return FOREVER.
  // 3) A.t is not NEVER neither FOREVER
  //   a) If A < B (A.t < B.t or A.t == B.t and A.m < B.m) return NEVER
  //   b) A >= B
  //     i)   If A.t >= B.t = 0 and A.m >= B.m return (A.t - B.t, A.m - B.m)
  //     ii)  If A.t >= B.t > 0 and A.m >= B.m return (A.t - B.t, UINT_MAX)
  //     iii) If A.t >= B.t > 0 and A.m < B.m return (A.t - B.t - 1, UINT_MAX)

  if (next_event_tag.time == NEVER || lf_tag_compare(next_event_tag, minimum_delay) < 0)
    return NEVER_TAG;
  if (next_event_tag.time == FOREVER)
    return FOREVER_TAG;
  tag_t result = {.time = next_event_tag.time - minimum_delay.time,
                  .microstep = next_event_tag.microstep - minimum_delay.microstep};
  if (next_event_tag.microstep < minimum_delay.microstep) {
    result.time -= 1;
    result.microstep = UINT_MAX;
  } else {
    if (minimum_delay.time == 0) {
      //
    } else {
      result.microstep = UINT_MAX;
    }
  }
  return result;
}

tag_t downstream_next_event_tag(scheduling_node_t* target_node, uint16_t node_sending_new_NET_id) {
  if (is_in_zero_delay_cycle(target_node)) {
    return NEVER_TAG;
  }

  tag_t result = FOREVER_TAG;
  scheduling_node_t* node_sending_new_NET = rti_common->scheduling_nodes[node_sending_new_NET_id];
  if (is_in_zero_delay_cycle(node_sending_new_NET)) {
    return NEVER_TAG;
  }

  int n = rti_common->number_of_scheduling_nodes;
  int index = target_node->id * n + node_sending_new_NET_id;
  tag_t candidate = get_dnet_candidate(node_sending_new_NET->next_event, rti_common->min_delays[index]);

  if (lf_tag_compare(target_node->last_DNET, candidate) >= 0) {
    // This function is called because a downstream node of target_node sent a new NET.
    // If the candidate computed by that downstream node is earlier than or equal to the last DNET,
    // this candidate must be the minimum among every candidate.
    // Else if this candidate is later than the last DNET, we need to loop up every downstream node
    // to compute the DNET value.
    result = candidate;
  } else {
    for (int j = 0; j < n; j++) {
      if (target_node->id != j && (lf_tag_compare(rti_common->min_delays[target_node->id * n + j], FOREVER_TAG) != 0)) {
        // The node j is a downstream node and not the target node itself.
        scheduling_node_t* target_dowstream = rti_common->scheduling_nodes[j];
        // if (is_in_zero_delay_cycle(target_dowstream)) {
        //   // The target node is an upstream of ZDC. Do not send DNET to this node.
        //   return NEVER_TAG;
        // }

        // Minimum tag increment between the node and its downstream node.
        tag_t delay = rti_common->min_delays[target_node->id * n + j];
        candidate = get_dnet_candidate(target_dowstream->next_event, delay);

        if (lf_tag_compare(result, candidate) > 0) {
          result = candidate;
        }
      }
    }
  }
  if (result.time < start_time) {
    // DNET with the time smaller than the start time acts as the same as DNET of the NEVER tag.
    // Thus, set the result as NEVER_TAG to prevent sending unnecessary DNETs.
    result = NEVER_TAG;
  }

  return result;
}

bool is_in_zero_delay_cycle(scheduling_node_t* node) {
  update_min_delays();
  return node->flags & IS_IN_ZERO_DELAY_CYCLE;
}

bool is_in_cycle(scheduling_node_t* node) {
  update_min_delays();
  return node->flags & IS_IN_CYCLE;
}

#endif
