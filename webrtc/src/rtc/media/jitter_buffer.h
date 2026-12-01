/**
 * Jitter Buffer Implementation
 *
 * Bounded RTP sequence reordering and timestamp-paced delivery
 */
#ifndef JITTER_BUFFER_H
#define JITTER_BUFFER_H

#include "turbo_rtp.h"
#include <stddef.h>
#include <stdint.h>
#include <turbo_export.h>

#ifdef __cplusplus
extern "C" {
#endif

/* =============================================================================
 * Constants
 * ============================================================================= */

#define JITTER_BUFFER_SIZE 256 /* Must be power of 2 */
#define JITTER_BUFFER_MASK (JITTER_BUFFER_SIZE - 1)

/* =============================================================================
 * Types
 * ============================================================================= */

typedef struct {
  uint8_t *data;
  size_t len;
  uint16_t sequence;
  uint32_t timestamp;
  int marker;
  int valid;
  /* For a missing sequence only: bounded feedback submission state.
   * sequence is the same ring tag used by received packets. */
  uint64_t last_nack_ms;
  uint32_t nack_wait_ms;
  uint8_t nack_attempts;
} jitter_slot_t;

typedef struct jitter_buffer_s {
  jitter_slot_t slots[JITTER_BUFFER_SIZE];
  uint8_t *data_buffer; /* Pre-allocated data storage */
  size_t slot_size;     /* Max size per slot */

  /* State */
  uint16_t next_seq_out; /* Next sequence to output */
  int initialized;
  uint32_t clock_rate;
  /* First admitted packet anchors local monotonic time. Advance the
   * RTP reference on ordered retirement, including timestamp wrap. */
  uint64_t origin_ms;
  uint32_t reference_timestamp;
  int64_t reference_ticks;

  /* Authenticated receive identity and latest SR. A CNAME is counted
   * bytes; only an explicit matching CNAME creates a sync group. */
  uint32_t source_ssrc;
  int has_source_ssrc;
  uint32_t sr_timestamp;
  uint64_t sr_ntp;
  uint8_t cname[255];
  size_t cname_len;
  int has_sr;
  int has_sr_rate;
  double sr_rate_error_ppm;  /* Filtered source-local estimate. */
  double sr_rate_sample_ppm; /* Latest admitted interval, controller only. */

  /* Fixed common group anchor and bounded nonnegative hold in addition
   * to configured delay. New usable SR pairs set a finite hold target. */
  size_t sync_members;
  uint64_t sync_ntp;
  int64_t sync_local_ms;
  uint32_t sync_delay_ms;
  uint32_t sync_target_delay_ms;
  uint64_t sync_target_ntp;
  uint64_t sync_target_seen_ms;
  uint64_t sync_last_slew_ms;

  /* Configured floor and separate RFC 3550-driven network margin.
   * Stable CNAME groups share one network margin, not clock error. */
  uint32_t adaptive_delay_ms;
  uint64_t adaptive_last_update_ms;
  uint64_t last_packet_ms;
  uint32_t target_delay_ms;
  uint32_t min_delay_ms;
  uint32_t max_delay_ms;
  uint64_t jitter_q4;
  uint32_t last_transit;
  int has_transit;

  /* Statistics */
  uint64_t packets_in;
  uint64_t packets_out;
  uint64_t packets_lost;
  uint64_t packets_late;
  uint64_t packets_duplicate;
} jitter_buffer_t;

/* =============================================================================
 * Functions
 * ============================================================================= */

/**
 * Create jitter buffer
 *
 * @param clock_rate    RTP clock rate (e.g., 48000 for audio, 90000 for video)
 * @param target_delay  Target delay in milliseconds
 * @param slot_size     Maximum size of each packet
 * @return              Jitter buffer, or NULL on error
 */
TURBO_MEDIA_API jitter_buffer_t *jitter_buffer_create(uint32_t clock_rate, uint32_t target_delay_ms,
                                                size_t slot_size);

/**
 * Destroy jitter buffer
 */
TURBO_MEDIA_API void jitter_buffer_destroy(jitter_buffer_t *jb);

/**
 * Reset jitter buffer state
 */
TURBO_MEDIA_API void jitter_buffer_reset(jitter_buffer_t *jb);

/* Supply authenticated control information for the actual receive SSRC.
 * These functions run on the same owner as put/get. A zero SR NTP means
 * the sender has no usable clock. New CNAME invalidates a prior binding. */
TURBO_MEDIA_API int jitter_buffer_record_sender_report(jitter_buffer_t *jb,
    uint32_t ssrc, uint64_t ntp, uint32_t timestamp);
TURBO_MEDIA_API int jitter_buffer_record_cname(jitter_buffer_t *jb,
    uint32_t ssrc, const char *cname, size_t cname_len);

/* Duration-weighted SR rate estimate relative to nominal RTP clock
 * (positive = faster). First usable pair seeds; later pairs use weight
 * interval_seconds / (interval_seconds + 10). Requires a forward RTP
 * interval below half-modulus (nominal span too), assuming actual
 * motion below half a cycle. Raw magnitude above 2000 ppm or an
 * ambiguous/non-forward interval invalidates the estimate; next usable
 * pair seeds afresh. No arrival clock, group membership or retiming.
 * Returns 0 on success, -1 when unavailable; output untouched on failure. */
TURBO_MEDIA_API int jitter_buffer_sender_rate_error_ppm(const jitter_buffer_t *jb,
    double *ppm);

/* Align all eligible same-CNAME groups of at least two active receive
 * buffers. Group formation uses their existing local RTP deadlines and
 * SR maps; no track is accelerated, and total delay must fit its maximum.
 * Groups with unavailable/conflicting clocks remain explicitly local.
 * Each new usable SR pair sets one absolute hold target within the
 * delay budget. Stable groups move toward it by at most 1 ms per poll,
 * at least 100 ms between steps, without banking missed steps.
 * A target expires 30 s after first observation on the receive owner;
 * invalid rates or a latest-sample residual above 500 ppm relative to
 * the filtered estimate cancel the target. No extrapolation.
 * The same owner poll adapts a separate network margin from 4x
 * interarrival jitter above the configured floor: grow at most 5 ms
 * per 100 ms, shrink at most 1 ms per second, use observations no older
 * than 2 s. A stable group shares the largest demand capped by its
 * tightest remaining delay capacity. Clock phase excludes this margin.
 * now_ms is the receive owner's monotonic poll clock.
 * Returns the number of currently synchronized tracks. */
TURBO_MEDIA_API size_t jitter_buffer_synchronize(jitter_buffer_t *const *buffers,
    size_t count, uint64_t now_ms);

/* Observe the clock-aligned packet deadline (excluding the common
 * adaptive network margin) minus the fixed common deadline inferred
 * from the latest SR at the current RTP reference, rounded to ms.
 * Positive means the local schedule is late; negative means early.
 * Returns 0 with a measurement, -1 when no usable group mapping exists.
 * No deadline is changed. On failure the output is untouched. */
TURBO_MEDIA_API int jitter_buffer_playout_phase_error_ms(const jitter_buffer_t *jb,
    int64_t *error_ms);

/**
 * Insert packet into jitter buffer
 *
 * @param jb        Jitter buffer
 * @param pkt       RTP packet
 * @param now_ms    Current time in milliseconds
 * @return          0 on success, -1 on error, 1 if duplicate
 */
TURBO_MEDIA_API int jitter_buffer_put(jitter_buffer_t *jb, const rtp_packet_t *pkt, uint64_t now_ms);

/**
 * Get next packet from jitter buffer
 *
 * @param jb        Jitter buffer
 * @param data      Output buffer for packet data
 * @param max_len   Output buffer size
 * @param len       Output: actual data length
 * @param timestamp Output: RTP timestamp
 * @param now_ms    Current time in milliseconds
 * @return          1 if packet available, 0 if not due, -1 on invalid input
 *                  or ambiguous timestamp. Missing sequences are retired
 *                  when the next queued packet is due and counted as lost.
 */
TURBO_MEDIA_API int jitter_buffer_get(jitter_buffer_t *jb, uint8_t *data, size_t max_len, size_t *len,
                                uint32_t *timestamp, uint64_t now_ms);

/**
 * Get next packet from jitter buffer and also return the RTP marker bit.
 *
 * Same semantics
 * as jitter_buffer_get().
 */
TURBO_MEDIA_API int jitter_buffer_get_ex(jitter_buffer_t *jb, uint8_t *data, size_t max_len, size_t *len,
                                   uint32_t *timestamp, int *marker, uint64_t now_ms);

/**
 * Peek at next packet timestamp without removing
 *
 * @param jb        Jitter buffer
 * @param timestamp Output: next packet timestamp
 * @return          1 if packet available, 0 if empty
 */
TURBO_MEDIA_API int jitter_buffer_peek(jitter_buffer_t *jb, uint32_t *timestamp);

/**
 * Get applied total delay (configured floor + sync hold + network margin) in ms
 */
TURBO_MEDIA_API uint32_t jitter_buffer_get_delay(const jitter_buffer_t *jb);

/**
 * Get estimated jitter in milliseconds
 */
TURBO_MEDIA_API uint32_t jitter_buffer_get_jitter(const jitter_buffer_t *jb);

/**
 * Get number of packets currently buffered
 */
TURBO_MEDIA_API int jitter_buffer_get_count(const jitter_buffer_t *jb);

/**
 * Check if jitter buffer is empty
 */
TURBO_MEDIA_API int jitter_buffer_is_empty(const jitter_buffer_t *jb);

/**
 * Get missing sequence numbers still eligible for repair. A gap is
 * bounded by the next queued packet's actual playout deadline,
 * including sync and adaptive delay. Missing timestamps are unknown.
 * A repair must be expected strictly before that deadline.
 * Each sequence may be requested at most three times; retry interval
 * is max(20 ms, measured repair duration), or 100 ms if unavailable.
 * An outstanding request also retains its original interval, so a new
 * shorter estimate cannot prematurely retransmit it. Query is read-only:
 * account for an actual feedback submission with jitter_buffer_record_nack.
 *
 * @param jb        Jitter buffer
 * @param missing   Output array of missing sequence numbers
 * @param max_count Maximum sequences to return
 * @param now_ms    Receive owner's monotonic clock
 * @param repair_ms Estimated full repair duration; zero if unavailable
 *                  (only already-due gaps are excluded)
 * @return          Number of eligible missing sequences
 */
TURBO_MEDIA_API int jitter_buffer_get_missing(jitter_buffer_t *jb, uint16_t *missing, int max_count,
    uint64_t now_ms, uint32_t repair_ms);

/* On the receive owner, record only the selected sequences when their
 * protected NACK is submitted to transport. No successful wire egress
 * is implied. A recovered/retired sequence has no pending retry state. */
TURBO_MEDIA_API void jitter_buffer_record_nack(jitter_buffer_t *jb,
    const uint16_t *missing, int count, uint64_t now_ms, uint32_t repair_ms);

/**
 * Clamp configured playout delay to the given bounds
 */
TURBO_MEDIA_API void jitter_buffer_set_delay_bounds(jitter_buffer_t *jb, uint32_t min_ms,
                                              uint32_t max_ms);

#ifdef __cplusplus
}
#endif

#endif /* JITTER_BUFFER_H */
