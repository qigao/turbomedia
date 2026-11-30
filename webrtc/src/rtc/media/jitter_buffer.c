/**
 * Jitter Buffer Implementation
 *
 * Bounded sequence reordering with RTP-clock playout deadlines
 */
#include "jitter_buffer.h"
#include <stdlib.h>
#include <string.h>

jitter_buffer_t *jitter_buffer_create(uint32_t clock_rate, uint32_t target_delay_ms,
                                      size_t slot_size) {
  if (!clock_rate || !slot_size || slot_size > SIZE_MAX / JITTER_BUFFER_SIZE)
    return NULL;
  jitter_buffer_t *jb = (jitter_buffer_t *)calloc(1, sizeof(jitter_buffer_t));
  if (!jb) return NULL;

  /* Allocate contiguous data buffer */
  jb->data_buffer = (uint8_t *)calloc(JITTER_BUFFER_SIZE, slot_size);
  if (!jb->data_buffer) {
    free(jb);
    return NULL;
  }

  jb->slot_size = slot_size;
  jb->clock_rate = clock_rate;
  jb->target_delay_ms = target_delay_ms;
  jb->min_delay_ms = 10;
  jb->max_delay_ms = 500;

  /* Initialize slots */
  for (int i = 0; i < JITTER_BUFFER_SIZE; i++) {
    jb->slots[i].data = jb->data_buffer + (i * slot_size);
    jb->slots[i].valid = 0;
  }

  return jb;
}

void jitter_buffer_destroy(jitter_buffer_t *jb) {
  if (!jb) return;
  if (jb->data_buffer) {
    free(jb->data_buffer);
  }
  free(jb);
}

static void clear_sync(jitter_buffer_t *jb) {
  jb->sync_members = 0;
  jb->sync_ntp = 0;
  jb->sync_local_ms = 0;
  jb->sync_delay_ms = 0;
  jb->sync_target_delay_ms = 0;
  jb->sync_target_ntp = 0;
  jb->sync_target_seen_ms = 0;
  jb->sync_last_slew_ms = 0;
}

/* A new sender clock epoch cannot reuse an old rate sample or group. */
static void clear_sender_clock(jitter_buffer_t *jb) {
  jb->sr_timestamp = 0;
  jb->sr_ntp = 0;
  jb->has_sr = 0;
  jb->has_sr_rate = 0;
  clear_sync(jb);
}

void jitter_buffer_reset(jitter_buffer_t *jb) {
  if (!jb) return;

  for (int i = 0; i < JITTER_BUFFER_SIZE; i++) {
    jb->slots[i].valid = 0;
    jb->slots[i].nack_attempts = 0;
  }

  jb->initialized = 0;
  jb->next_seq_out = 0;
  jb->origin_ms = 0;
  jb->reference_timestamp = 0;
  jb->reference_ticks = 0;
  jb->has_source_ssrc = 0;
  jb->source_ssrc = 0;
  jb->cname_len = 0;
  clear_sender_clock(jb);
  jb->adaptive_delay_ms = 0;
  jb->adaptive_last_update_ms = 0;
  jb->last_packet_ms = 0;
  jb->jitter_q4 = 0;
  jb->last_transit = 0;
  jb->has_transit = 0;
  jb->packets_in = 0;
  jb->packets_out = 0;
  jb->packets_lost = 0;
  jb->packets_late = 0;
  jb->packets_duplicate = 0;
}

/* Nearest signed modular RTP tick distance. A half-modulus jump is
 * ambiguous, so never guess its direction. */
static int timestamp_position(const jitter_buffer_t *jb, uint32_t timestamp,
                              int64_t *position) {
  int64_t delta;
  if (rtp_timestamp_delta(timestamp, jb->reference_timestamp, &delta) != 0)
    return -1;
  if ((delta > 0 && jb->reference_ticks > INT64_MAX - delta) ||
      (delta < 0 && jb->reference_ticks < INT64_MIN - delta))
    return -1;
  *position = jb->reference_ticks + delta;
  return 0;
}

/* Compare exact RTP time against the monotonic deadline in milliseconds.
 * Split whole seconds from fractional ticks to avoid multiplying a long
 * running unwrapped timestamp by 1000. Round positive deadlines up. */
static int timestamp_due(const jitter_buffer_t *jb, int64_t ticks, uint64_t now_ms) {
  if (now_ms < jb->origin_ms) return 0;
  const uint64_t elapsed = now_ms - jb->origin_ms;
  const uint64_t delay = (uint64_t)jb->target_delay_ms + jb->sync_delay_ms +
      jb->adaptive_delay_ms;
  if (ticks < 0) {
    if (elapsed >= delay) return 1;
    const uint64_t need_ms = delay - elapsed;
    const uint64_t need_ticks = (need_ms * jb->clock_rate + 999u) / 1000u;
    const uint64_t magnitude = (uint64_t)(-(ticks + 1)) + 1u;
    return magnitude >= need_ticks;
  }
  if (elapsed < delay) return 0;
  const uint64_t available = elapsed - delay;
  const uint64_t seconds = (uint64_t)ticks / jb->clock_rate;
  const uint64_t remainder = (uint64_t)ticks % jb->clock_rate;
  if (available / 1000u != seconds)
    return available / 1000u > seconds;
  return (available % 1000u) * jb->clock_rate >= remainder * 1000u;
}

static void update_jitter(jitter_buffer_t *jb, uint32_t timestamp, uint64_t now_ms) {
  /* RFC 3550 A.8: transit is modulo 2^32 in RTP clock units. */
  const uint32_t arrival = (uint32_t)(now_ms / 1000u) * jb->clock_rate +
      (uint32_t)((now_ms % 1000u) * jb->clock_rate / 1000u);
  const uint32_t transit = arrival - timestamp;
  if (jb->has_transit) {
    const uint32_t difference = transit - jb->last_transit;
    const uint64_t magnitude = difference <= INT32_MAX ? difference :
        UINT64_C(4294967296) - difference;
    jb->jitter_q4 = jb->jitter_q4 + magnitude - ((jb->jitter_q4 + 8u) >> 4u);
  }
  jb->last_transit = transit;
  jb->has_transit = 1;
  jb->last_packet_ms = now_ms;
}

static int claim_ssrc(jitter_buffer_t *jb, uint32_t ssrc) {
  if (jb->has_source_ssrc) return jb->source_ssrc == ssrc ? 0 : -1;
  jb->source_ssrc = ssrc;
  jb->has_source_ssrc = 1;
  return 0;
}

int jitter_buffer_record_sender_report(jitter_buffer_t *jb, uint32_t ssrc,
    uint64_t ntp, uint32_t timestamp) {
  if (!jb || !ssrc || claim_ssrc(jb, ssrc) != 0) return -1;
  if (!ntp) {
    clear_sender_clock(jb);
    return 0;
  }
  if (jb->has_sr) {
    const uint64_t advance = ntp - jb->sr_ntp;
    if (!advance || advance >= (UINT64_C(1) << 63u)) return 0;

    /* Observe the sender's own time domain. Do not infer a wrap count
     * beyond the forward RTP half-range. Reject implausible intervals
     * before filtering; they still supply the latest admitted SR map.
     * A valid interval seeds or updates the sole rate estimate using
     * its NTP duration, so frequent reports do not get equal weight
     * with much longer intervals. */
    int64_t ticks;
    const double seconds = (double)advance / 4294967296.0;
    const double expected = seconds * (double)jb->clock_rate;
    const int had_rate = jb->has_sr_rate;
    jb->has_sr_rate = 0;
    if (expected < 2147483648.0 &&
        rtp_timestamp_delta(timestamp, jb->sr_timestamp, &ticks) == 0 &&
        ticks > 0) {
      const double sample = ((double)ticks - expected) * 1000000.0 / expected;
      if (sample >= -2000.0 && sample <= 2000.0) {
        const double weight = seconds / (seconds + 10.0);
        jb->sr_rate_error_ppm = had_rate ?
            jb->sr_rate_error_ppm + weight * (sample - jb->sr_rate_error_ppm) :
            sample;
        jb->sr_rate_sample_ppm = sample;
        jb->has_sr_rate = 1;
      }
    }
  }
  jb->sr_ntp = ntp;
  jb->sr_timestamp = timestamp;
  jb->has_sr = 1;
  return 0;
}

int jitter_buffer_record_cname(jitter_buffer_t *jb, uint32_t ssrc,
    const char *cname, size_t cname_len) {
  if (!jb || !ssrc || !cname || !cname_len ||
      cname_len > sizeof(jb->cname) || claim_ssrc(jb, ssrc) != 0)
    return -1;
  if (jb->cname_len == cname_len && memcmp(jb->cname, cname, cname_len) == 0)
    return 0;
  if (jb->cname_len) {
    /* A changed synchronization identity requires a fresh SR pair. */
    clear_sender_clock(jb);
  }
  memcpy(jb->cname, cname, cname_len);
  jb->cname_len = cname_len;
  return 0;
}

int jitter_buffer_sender_rate_error_ppm(const jitter_buffer_t *jb, double *ppm) {
  if (!jb || !ppm || !jb->has_sr_rate) return -1;
  *ppm = jb->sr_rate_error_ppm;
  return 0;
}

static int eligible(const jitter_buffer_t *jb) {
  return jb && jb->initialized && jb->has_sr && jb->cname_len;
}

static int same_group(const jitter_buffer_t *a, const jitter_buffer_t *b) {
  return eligible(a) && eligible(b) && a->cname_len == b->cname_len &&
      memcmp(a->cname, b->cname, a->cname_len) == 0;
}

/* Preferred nominal deadline of the last ordered RTP reference,
 * excluding the sync hold and network margin. Round up to milliseconds. */
static int reference_deadline(const jitter_buffer_t *jb, int64_t *out) {
  if (jb->origin_ms > (uint64_t)INT64_MAX - jb->target_delay_ms) return -1;
  const int64_t origin = (int64_t)(jb->origin_ms + jb->target_delay_ms);
  const int64_t seconds = jb->reference_ticks / jb->clock_rate;
  if (seconds > (INT64_MAX - 1000) / 1000 ||
      seconds < (INT64_MIN + 1000) / 1000) return -1;
  const int64_t fraction = (jb->reference_ticks % jb->clock_rate) * 1000;
  const int64_t offset = seconds * 1000 + fraction / jb->clock_rate +
      (fraction > 0 && fraction % jb->clock_rate != 0);
  if (offset > INT64_MAX - origin) return -1;
  *out = origin + offset;
  return 0;
}

/* Convert a serial NTP difference to nearest milliseconds. Splitting the
 * Q32.32 representation keeps the computation within 64 bits. */
static int ntp_delta_ms(uint64_t ntp, uint64_t origin, int64_t *out) {
  const uint64_t difference = ntp - origin;
  if (difference == (UINT64_C(1) << 63u)) return -1;
  const int negative = difference > INT64_MAX;
  const uint64_t magnitude = negative ? 0u - difference : difference;
  const int64_t ms = (int64_t)((magnitude >> 32u) * 1000u +
      (((magnitude & UINT32_MAX) * 1000u + (UINT64_C(1) << 31u)) >> 32u));
  *out = negative ? -ms : ms;
  return 0;
}

static int group_candidate(const jitter_buffer_t *jb, uint64_t group_ntp, int64_t *out) {
  uint64_t ntp;
  int64_t deadline, offset;
  if (rtp_timestamp_map_ntp(jb->reference_timestamp, jb->sr_timestamp,
          jb->sr_ntp, jb->clock_rate, &ntp) != 0 ||
      reference_deadline(jb, &deadline) != 0 ||
      ntp_delta_ms(ntp, group_ntp, &offset) != 0 ||
      (offset < 0 && deadline > INT64_MAX + offset) ||
      (offset > 0 && deadline < INT64_MIN + offset))
    return -1;
  *out = deadline - offset;
  return 0;
}

int jitter_buffer_playout_phase_error_ms(const jitter_buffer_t *jb, int64_t *error_ms) {
  if (!jb || !error_ms || jb->sync_members < 2u || !eligible(jb)) return -1;
  int64_t candidate;
  if (group_candidate(jb, jb->sync_ntp, &candidate) != 0) return -1;
  /* Compare the clock-aligned schedule to the common origin. The
   * shared network margin is intentionally not a clock phase error. */
  if (jb->sync_local_ms < INT64_MIN + (int64_t)jb->sync_delay_ms) return -1;
  const int64_t initial = jb->sync_local_ms - (int64_t)jb->sync_delay_ms;
  if ((initial > 0 && candidate < INT64_MIN + initial) ||
      (initial < 0 && candidate > INT64_MAX + initial)) return -1;
  *error_ms = candidate - initial;
  return 0;
}

/* Each newly observed SR pair establishes one bounded absolute hold
 * target. Subsequent owner polls move toward it, not toward a moving
 * packet-reference residual. A missing, expired or unusable report
 * stops the controller without reverting the already applied hold. */
static void slew_group_member(jitter_buffer_t *jb, uint64_t now_ms) {
  if (now_ms < jb->sync_last_slew_ms || now_ms < jb->sync_target_seen_ms)
    return;
  if (jb->sync_target_ntp != jb->sr_ntp) {
    jb->sync_target_ntp = jb->sr_ntp;
    jb->sync_target_seen_ms = now_ms;
    jb->sync_target_delay_ms = jb->sync_delay_ms;
    int64_t phase;
    /* A smoothed value alone cannot qualify a newly inconsistent
     * report. Cancel its pending hold target until the raw interval and
     * the filtered estimate agree within the controller's tolerance. */
    const double innovation = jb->sr_rate_sample_ppm - jb->sr_rate_error_ppm;
    if (jb->has_sr_rate && innovation >= -500.0 && innovation <= 500.0 &&
        jitter_buffer_playout_phase_error_ms(jb, &phase) == 0) {
      const uint32_t headroom = jb->max_delay_ms > jb->target_delay_ms ?
          jb->max_delay_ms - jb->target_delay_ms : 0u;
      const uint32_t budget = headroom > jb->adaptive_delay_ms ?
          headroom - jb->adaptive_delay_ms : 0u;
      const int64_t hold = jb->sync_delay_ms;
      /* Clamp before subtraction, including extreme signed residuals. */
      if (phase >= hold)
        jb->sync_target_delay_ms = 0;
      else if (phase <= hold - (int64_t)budget)
        jb->sync_target_delay_ms = budget;
      else
        jb->sync_target_delay_ms = (uint32_t)(hold - phase);
    }
  }

  /* Freshness starts at the first owner poll that observes the new
   * SR. Never extrapolate it or bank correction steps across idle polls. */
  if (now_ms - jb->sync_target_seen_ms >= 30000u) {
    jb->sync_target_delay_ms = jb->sync_delay_ms;
    return;
  }
  if (now_ms - jb->sync_last_slew_ms < 100u) return;
  if (jb->sync_delay_ms > jb->sync_target_delay_ms)
    --jb->sync_delay_ms;
  else if (jb->sync_delay_ms < jb->sync_target_delay_ms)
    ++jb->sync_delay_ms;
  else
    return;
  jb->sync_last_slew_ms = now_ms;
}

/* Network delay consumes only unreserved capacity. The clock
 * controller in turn excludes the already applied network margin. */
static uint32_t adaptive_capacity(const jitter_buffer_t *jb) {
  const uint32_t reserved = jb->sync_delay_ms > jb->sync_target_delay_ms ?
      jb->sync_delay_ms : jb->sync_target_delay_ms;
  const uint32_t headroom = jb->max_delay_ms > jb->target_delay_ms ?
      jb->max_delay_ms - jb->target_delay_ms : 0u;
  return headroom > reserved ? headroom - reserved : 0u;
}

static int adaptive_recent(const jitter_buffer_t *jb, uint64_t now_ms) {
  return jb->initialized && now_ms >= jb->last_packet_ms &&
      now_ms - jb->last_packet_ms <= 2000u;
}

/* Initial policy: the configured delay is the floor. Add margin only
 * when four times RFC 3550 interarrival jitter exceeds that floor.
 * This is a variation heuristic, not a measured network quantile. */
static uint32_t adaptive_demand(const jitter_buffer_t *jb) {
  const uint64_t desired = (uint64_t)jitter_buffer_get_jitter(jb) * 4u;
  if (desired <= jb->target_delay_ms) return 0u;
  const uint64_t extra = desired - jb->target_delay_ms;
  return extra > UINT32_MAX ? UINT32_MAX : (uint32_t)extra;
}

static void adapt_delay(jitter_buffer_t *jb, uint32_t demand, uint32_t capacity,
    int allow_decrease, uint64_t now_ms) {
  const uint32_t target = demand < capacity ? demand : capacity;
  if (now_ms < jb->adaptive_last_update_ms) return;
  const uint64_t elapsed = now_ms - jb->adaptive_last_update_ms;
  if (jb->adaptive_delay_ms < target && elapsed >= 100u) {
    const uint32_t difference = target - jb->adaptive_delay_ms;
    jb->adaptive_delay_ms += difference < 5u ? difference : 5u;
  } else if (jb->adaptive_delay_ms > target && allow_decrease && elapsed >= 1000u) {
    --jb->adaptive_delay_ms;
  } else {
    return;
  }
  jb->adaptive_last_update_ms = now_ms;
}

static void adapt_local(jitter_buffer_t *jb, uint64_t now_ms) {
  if (adaptive_recent(jb, now_ms))
    adapt_delay(jb, adaptive_demand(jb), adaptive_capacity(jb), 1, now_ms);
}

/* A stable CNAME group has a single applied network margin: the largest
 * current demand, capped by the smallest unreserved capacity. Stale
 * members do not drive growth and prevent shrinkage until fresh.
 * Membership changes explicitly re-establish a common bounded margin. */
static void adapt_group(jitter_buffer_t *const *buffers, size_t count,
    size_t first, int formed, uint64_t now_ms) {
  jitter_buffer_t *leader = buffers[first];
  uint32_t capacity = UINT32_MAX;
  uint32_t demand = 0;
  uint32_t prior = 0;
  int recent = 0;
  int all_recent = 1;
  for (size_t j = first; j < count; ++j) {
    const jitter_buffer_t *jb = buffers[j];
    if (!same_group(leader, jb)) continue;
    const uint32_t available = adaptive_capacity(jb);
    if (available < capacity) capacity = available;
    if (jb->adaptive_delay_ms > prior) prior = jb->adaptive_delay_ms;
    if (adaptive_recent(jb, now_ms)) {
      const uint32_t needed = adaptive_demand(jb);
      if (needed > demand) demand = needed;
      recent = 1;
    } else {
      all_recent = 0;
    }
  }
  if (formed) {
    leader->adaptive_delay_ms = prior < capacity ? prior : capacity;
    leader->adaptive_last_update_ms = now_ms;
  } else if (recent) {
    adapt_delay(leader, demand, capacity, all_recent, now_ms);
  }
  for (size_t j = first; j < count; ++j) {
    jitter_buffer_t *jb = buffers[j];
    if (!same_group(leader, jb)) continue;
    jb->adaptive_delay_ms = leader->adaptive_delay_ms;
    jb->adaptive_last_update_ms = leader->adaptive_last_update_ms;
  }
}

size_t jitter_buffer_synchronize(jitter_buffer_t *const *buffers, size_t count,
    uint64_t now_ms) {
  size_t synchronized = 0;
  for (size_t i = 0; i < count; ++i) {
    jitter_buffer_t *leader = buffers[i];
    if (!eligible(leader)) {
      if (leader) {
        clear_sync(leader);
        adapt_local(leader, now_ms);
      }
      continue;
    }
    size_t earlier = 0;
    for (; earlier < i; ++earlier) {
      if (same_group(buffers[earlier], leader)) break;
    }
    if (earlier < i) continue;

    size_t members = 0;
    int unchanged = leader->sync_members != 0;
    for (size_t j = i; j < count; ++j) {
      const jitter_buffer_t *jb = buffers[j];
      if (!same_group(leader, jb)) continue;
      ++members;
      if (jb->sync_members != leader->sync_members ||
          jb->sync_ntp != leader->sync_ntp ||
          jb->sync_local_ms != leader->sync_local_ms)
        unchanged = 0;
    }
    if (members >= 2u && unchanged && leader->sync_members == members) {
      for (size_t j = i; j < count; ++j) {
        if (same_group(leader, buffers[j])) slew_group_member(buffers[j], now_ms);
      }
      adapt_group(buffers, count, i, 0, now_ms);
      synchronized += members;
      continue;
    }

    uint64_t group_ntp = 0;
    int64_t latest = INT64_MIN;
    int valid = members >= 2u &&
        rtp_timestamp_map_ntp(leader->reference_timestamp, leader->sr_timestamp,
            leader->sr_ntp, leader->clock_rate, &group_ntp) == 0;
    for (size_t j = i; valid && j < count; ++j) {
      const jitter_buffer_t *jb = buffers[j];
      if (!same_group(leader, jb)) continue;
      int64_t candidate;
      if (group_candidate(jb, group_ntp, &candidate) != 0) {
        valid = 0;
      } else if (candidate > latest) {
        latest = candidate;
      }
    }
    /* The group uses the latest preferred origin. No earlier deadline
     * and no delay beyond the configured buffering budget. */
    for (size_t j = i; valid && j < count; ++j) {
      const jitter_buffer_t *jb = buffers[j];
      if (!same_group(leader, jb)) continue;
      int64_t candidate;
      const uint32_t budget = jb->max_delay_ms > jb->target_delay_ms ?
          jb->max_delay_ms - jb->target_delay_ms : 0u;
      if (group_candidate(jb, group_ntp, &candidate) != 0 ||
          (uint64_t)latest - (uint64_t)candidate > budget)
        valid = 0;
    }
    for (size_t j = i; j < count; ++j) {
      jitter_buffer_t *jb = buffers[j];
      if (!same_group(leader, jb)) continue;
      clear_sync(jb);
      if (valid) {
        int64_t candidate;
        if (group_candidate(jb, group_ntp, &candidate) == 0) {
          jb->sync_members = members;
          jb->sync_ntp = group_ntp;
          jb->sync_local_ms = latest;
          jb->sync_delay_ms = (uint32_t)((uint64_t)latest - (uint64_t)candidate);
          jb->sync_target_delay_ms = jb->sync_delay_ms;
          jb->sync_target_ntp = jb->sr_ntp;
          jb->sync_target_seen_ms = now_ms;
          jb->sync_last_slew_ms = now_ms;
          ++synchronized;
        }
      } else {
        adapt_local(jb, now_ms);
      }
    }
    if (valid) adapt_group(buffers, count, i, 1, now_ms);
  }
  return synchronized;
}

int jitter_buffer_put(jitter_buffer_t *jb, const rtp_packet_t *pkt, uint64_t now_ms) {
  if (!jb || !pkt || pkt->payload_len > jb->slot_size ||
      (!pkt->payload && pkt->payload_len) ||
      claim_ssrc(jb, pkt->header.ssrc) != 0) return -1;

  const uint16_t seq = pkt->header.sequence;
  const uint32_t ts = pkt->header.timestamp;

  if (!jb->initialized) {
    jb->next_seq_out = seq;
    jb->origin_ms = now_ms;
    jb->adaptive_last_update_ms = now_ms;
    jb->reference_timestamp = ts;
    jb->reference_ticks = 0;
    jb->initialized = 1;
  }

  const int diff = rtp_seq_diff(seq, jb->next_seq_out);
  if (diff >= JITTER_BUFFER_SIZE / 2 || diff <= -JITTER_BUFFER_SIZE / 2 ||
      (diff < 0 && (jb->packets_out || jb->packets_lost))) {
    jb->packets_late++;
    return -1;
  }
  if (diff < 0) {
    /* Before the first retirement, allow earlier reordered packets
     * only if the whole pending window still fits. */
    for (size_t i = 0; i < JITTER_BUFFER_SIZE; ++i) {
      if (jb->slots[i].valid &&
          rtp_seq_diff(jb->slots[i].sequence, seq) >= JITTER_BUFFER_SIZE / 2) {
        jb->packets_late++;
        return -1;
      }
    }
  }
  jitter_slot_t *slot = &jb->slots[seq & JITTER_BUFFER_MASK];
  if (slot->valid && slot->sequence == seq) {
    jb->packets_duplicate++;
    return 1;
  }
  int64_t position;
  if (timestamp_position(jb, ts, &position) != 0) return -1;

  if (diff < 0) jb->next_seq_out = seq;
  if (pkt->payload_len) memcpy(slot->data, pkt->payload, pkt->payload_len);
  slot->len = pkt->payload_len;
  slot->sequence = seq;
  slot->timestamp = ts;
  slot->marker = pkt->header.marker ? 1 : 0;
  slot->nack_attempts = 0;
  slot->valid = 1;
  jb->packets_in++;
  update_jitter(jb, ts, now_ms);
  return 0;
}

/* Find the closest queued sequence in the same bounded admission window.
 * Gaps remain visible to NACK until the next actual media deadline. */
static jitter_slot_t *next_queued(jitter_buffer_t *jb, unsigned *gap) {
  for (unsigned i = 0; i < JITTER_BUFFER_SIZE / 2u; ++i) {
    const uint16_t seq = (uint16_t)(jb->next_seq_out + i);
    jitter_slot_t *slot = &jb->slots[seq & JITTER_BUFFER_MASK];
    if (slot->valid && slot->sequence == seq) {
      *gap = i;
      return slot;
    }
  }
  return NULL;
}

/* Both ambiguous retirement and normal playout consume the same
 * sequence window, including missing sequences and their retry state. */
static void retire_window(jitter_buffer_t *jb, unsigned gap) {
  for (unsigned i = 0; i <= gap; ++i) {
    const uint16_t seq = (uint16_t)(jb->next_seq_out + i);
    jitter_slot_t *slot = &jb->slots[seq & JITTER_BUFFER_MASK];
    slot->valid = 0;
    slot->nack_attempts = 0;
  }
  jb->next_seq_out = (uint16_t)(jb->next_seq_out + gap + 1u);
}

int jitter_buffer_get_ex(jitter_buffer_t *jb, uint8_t *data, size_t max_len, size_t *len,
                         uint32_t *timestamp, int *marker, uint64_t now_ms) {
  if (!jb || !data || !len) return -1;
  if (!jb->initialized) return 0;

  unsigned gap;
  jitter_slot_t *slot = next_queued(jb, &gap);
  if (!slot) return 0;

  int64_t position;
  if (timestamp_position(jb, slot->timestamp, &position) != 0) {
    /* A discontinuous ambiguous packet cannot pin the queue. */
    jb->packets_lost += gap + 1u;
    retire_window(jb, gap);
    return -1;
  }
  if (!timestamp_due(jb, position, now_ms)) return 0;
  if (slot->len > max_len) return -1;

  memcpy(data, slot->data, slot->len);
  *len = slot->len;
  if (timestamp) *timestamp = slot->timestamp;
  if (marker) *marker = slot->marker;
  jb->reference_timestamp = slot->timestamp;
  jb->reference_ticks = position;
  jb->packets_lost += gap;
  retire_window(jb, gap);
  jb->packets_out++;
  return 1;
}

int jitter_buffer_get(jitter_buffer_t *jb, uint8_t *data, size_t max_len, size_t *len,
                      uint32_t *timestamp, uint64_t now_ms) {
  return jitter_buffer_get_ex(jb, data, max_len, len, timestamp, NULL, now_ms);
}

int jitter_buffer_peek(jitter_buffer_t *jb, uint32_t *timestamp) {
  if (!jb || !jb->initialized) return 0;

  int slot_idx = jb->next_seq_out & JITTER_BUFFER_MASK;
  jitter_slot_t *slot = &jb->slots[slot_idx];

  if (!slot->valid) return 0;

  if (timestamp) {
    *timestamp = slot->timestamp;
  }
  return 1;
}

uint32_t jitter_buffer_get_delay(const jitter_buffer_t *jb) {
  return jb ? jb->target_delay_ms + jb->sync_delay_ms + jb->adaptive_delay_ms : 0u;
}

uint32_t jitter_buffer_get_jitter(const jitter_buffer_t *jb) {
  if (!jb) return 0;
  const uint64_t jitter_ms = (jb->jitter_q4 * 1000u) / ((uint64_t)jb->clock_rate * 16u);
  return jitter_ms > UINT32_MAX ? UINT32_MAX : (uint32_t)jitter_ms;
}

int jitter_buffer_get_count(const jitter_buffer_t *jb) {
  if (!jb) return 0;

  int count = 0;
  for (int i = 0; i < JITTER_BUFFER_SIZE; i++) {
    if (jb->slots[i].valid) count++;
  }
  return count;
}

int jitter_buffer_is_empty(const jitter_buffer_t *jb) { return jitter_buffer_get_count(jb) == 0; }

enum {
  JITTER_NACK_MAX_ATTEMPTS = 3,
  JITTER_NACK_MIN_INTERVAL_MS = 20,
  JITTER_NACK_UNKNOWN_INTERVAL_MS = 100
};

static uint32_t nack_interval_ms(uint32_t repair_ms) {
  if (!repair_ms) return JITTER_NACK_UNKNOWN_INTERVAL_MS;
  return repair_ms < JITTER_NACK_MIN_INTERVAL_MS ?
      JITTER_NACK_MIN_INTERVAL_MS : repair_ms;
}

static int nack_retry_due(const jitter_slot_t *slot, uint16_t seq,
                          uint64_t now_ms, uint32_t interval_ms) {
  if (!slot->nack_attempts || slot->sequence != seq) return 1;
  if (slot->nack_attempts >= JITTER_NACK_MAX_ATTEMPTS ||
      now_ms < slot->last_nack_ms) return 0;
  const uint32_t wait = slot->nack_wait_ms > interval_ms ?
      slot->nack_wait_ms : interval_ms;
  return now_ms - slot->last_nack_ms >= wait;
}

int jitter_buffer_get_missing(jitter_buffer_t *jb, uint16_t *missing, int max_count,
    uint64_t now_ms, uint32_t repair_ms) {
  if (!jb || !missing || !jb->initialized || max_count <= 0 ||
      now_ms > UINT64_MAX - repair_ms) return 0;
  const uint64_t arrival_ms = now_ms + repair_ms;
  const uint32_t interval = nack_interval_ms(repair_ms);
  int count = 0;
  unsigned first = 0;
  /* Each gap retires no later than its following queued packet's
   * deadline. Its own missing timestamp is unknown: do not invent
   * one or use a later, unrelated packet to extend its lifetime. */
  for (unsigned i = 0; i < JITTER_BUFFER_SIZE / 2u && count < max_count; ++i) {
    const uint16_t seq = (uint16_t)(jb->next_seq_out + i);
    const jitter_slot_t *slot = &jb->slots[seq & JITTER_BUFFER_MASK];
    if (!slot->valid || slot->sequence != seq) continue;
    int64_t position;
    if (first < i && timestamp_position(jb, slot->timestamp, &position) == 0 &&
        !timestamp_due(jb, position, arrival_ms)) {
      for (unsigned j = first; j < i && count < max_count; ++j) {
        const uint16_t gap_seq = (uint16_t)(jb->next_seq_out + j);
        const jitter_slot_t *gap_slot = &jb->slots[gap_seq & JITTER_BUFFER_MASK];
        if (nack_retry_due(gap_slot, gap_seq, now_ms, interval))
          missing[count++] = gap_seq;
      }
    }
    first = i + 1u;
  }
  return count;
}

void jitter_buffer_record_nack(jitter_buffer_t *jb, const uint16_t *missing,
    int count, uint64_t now_ms, uint32_t repair_ms) {
  const uint32_t interval = nack_interval_ms(repair_ms);
  for (int i = 0; i < count; ++i) {
    const uint16_t seq = missing[i];
    const int diff = rtp_seq_diff(seq, jb->next_seq_out);
    if (diff < 0 || diff >= JITTER_BUFFER_SIZE / 2) continue;
    jitter_slot_t *slot = &jb->slots[seq & JITTER_BUFFER_MASK];
    if (slot->valid || !nack_retry_due(slot, seq, now_ms, interval)) continue;
    if (slot->sequence != seq) {
      slot->sequence = seq;
      slot->nack_attempts = 0;
    }
    ++slot->nack_attempts;
    slot->last_nack_ms = now_ms;
    slot->nack_wait_ms = interval;
  }
}

void jitter_buffer_set_delay_bounds(jitter_buffer_t *jb, uint32_t min_ms, uint32_t max_ms) {
  if (!jb || min_ms > max_ms) return;
  clear_sync(jb);
  jb->min_delay_ms = min_ms;
  jb->max_delay_ms = max_ms;

  if (jb->target_delay_ms < min_ms) jb->target_delay_ms = min_ms;
  if (jb->target_delay_ms > max_ms) jb->target_delay_ms = max_ms;
  const uint32_t capacity = adaptive_capacity(jb);
  if (jb->adaptive_delay_ms > capacity) jb->adaptive_delay_ms = capacity;
}
