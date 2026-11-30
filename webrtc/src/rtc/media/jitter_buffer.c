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

void jitter_buffer_reset(jitter_buffer_t *jb) {
  if (!jb) return;

  for (int i = 0; i < JITTER_BUFFER_SIZE; i++) {
    jb->slots[i].valid = 0;
  }

  jb->initialized = 0;
  jb->next_seq_out = 0;
  jb->origin_ms = 0;
  jb->reference_timestamp = 0;
  jb->reference_ticks = 0;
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
  const uint32_t distance = timestamp - jb->reference_timestamp;
  if (distance == UINT32_C(0x80000000)) return -1;
  const int64_t delta = distance <= INT32_MAX ? (int64_t)distance :
      (int64_t)distance - INT64_C(4294967296);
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
  if (ticks < 0) {
    if (elapsed >= jb->target_delay_ms) return 1;
    const uint64_t need_ms = jb->target_delay_ms - elapsed;
    const uint64_t need_ticks = (need_ms * jb->clock_rate + 999u) / 1000u;
    const uint64_t magnitude = (uint64_t)(-(ticks + 1)) + 1u;
    return magnitude >= need_ticks;
  }
  if (elapsed < jb->target_delay_ms) return 0;
  const uint64_t available = elapsed - jb->target_delay_ms;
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
}

int jitter_buffer_put(jitter_buffer_t *jb, const rtp_packet_t *pkt, uint64_t now_ms) {
  if (!jb || !pkt || pkt->payload_len > jb->slot_size ||
      (!pkt->payload && pkt->payload_len)) return -1;

  const uint16_t seq = pkt->header.sequence;
  const uint32_t ts = pkt->header.timestamp;

  if (!jb->initialized) {
    jb->next_seq_out = seq;
    jb->origin_ms = now_ms;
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
    jb->next_seq_out = (uint16_t)(slot->sequence + 1u);
    slot->valid = 0;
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
  jb->next_seq_out = (uint16_t)(slot->sequence + 1u);
  slot->valid = 0;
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

uint32_t jitter_buffer_get_delay(const jitter_buffer_t *jb) { return jb ? jb->target_delay_ms : 0; }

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

int jitter_buffer_get_missing(jitter_buffer_t *jb, uint16_t *missing, int max_count) {
  if (!jb || !missing || !jb->initialized || max_count <= 0) return 0;
  int last = 0;
  for (int i = JITTER_BUFFER_SIZE / 2 - 1; i > 0; --i) {
    const uint16_t seq = (uint16_t)(jb->next_seq_out + i);
    const jitter_slot_t *slot = &jb->slots[seq & JITTER_BUFFER_MASK];
    if (slot->valid && slot->sequence == seq) {
      last = i;
      break;
    }
  }
  int count = 0;
  for (int i = 0; i < last && count < max_count; ++i) {
    const uint16_t seq = (uint16_t)(jb->next_seq_out + i);
    const jitter_slot_t *slot = &jb->slots[seq & JITTER_BUFFER_MASK];
    if (!slot->valid || slot->sequence != seq)
      missing[count++] = seq;
  }
  return count;
}

void jitter_buffer_set_delay_bounds(jitter_buffer_t *jb, uint32_t min_ms, uint32_t max_ms) {
  if (!jb || min_ms > max_ms) return;
  jb->min_delay_ms = min_ms;
  jb->max_delay_ms = max_ms;

  if (jb->target_delay_ms < min_ms) jb->target_delay_ms = min_ms;
  if (jb->target_delay_ms > max_ms) jb->target_delay_ms = max_ms;
}
