#ifndef TURBO_SIP_GATEWAY_RTC_LEG_H
#define TURBO_SIP_GATEWAY_RTC_LEG_H

#include <core/tstr.h>
#include "gateway.h"
#include <stddef.h>
#include <stdint.h>

enum { GATEWAY_PCM_SAMPLES = 160, GATEWAY_SDP_BYTES = 32768 };

typedef struct gateway_rtc_leg gateway_rtc_leg;
typedef struct gateway_video_frame gateway_video_frame;

gateway_rtc_leg *gateway_rtc_start(vstr offer, int loopback, const char *stun, const char *turn,
                                   int allow_video);
void gateway_rtc_stop(gateway_rtc_leg *leg);
int gateway_desk_config_valid(const gateway_desk_config *config, unsigned capacity);
gateway_rtc_leg *gateway_rtc_start_desk(const gateway_desk_config *config, unsigned slot, vstr caller);
void gateway_rtc_desk_digit(gateway_rtc_leg *leg, char digit);
uint32_t gateway_rtc_desk_input(const gateway_rtc_leg *leg);
/* Gateway owner only. Snapshot the local DTMF window without a control request. */
uint32_t gateway_desk_input_window(const sip_gateway *gateway, unsigned slot);
int gateway_rtc_desk_finished(const gateway_rtc_leg *leg);
int gateway_rtc_ended(const gateway_rtc_leg *leg);
int gateway_rtc_ready(const gateway_rtc_leg *leg);
void gateway_rtc_destroy(gateway_rtc_leg *leg);
tstr gateway_rtc_take_answer(gateway_rtc_leg *leg);
void gateway_rtc_enable_media(gateway_rtc_leg *leg);
int gateway_rtc_has_video(const gateway_rtc_leg *leg);
void gateway_rtc_push_video(gateway_rtc_leg *leg, const uint8_t *packet, size_t bytes,
                            uint8_t payload_type);
const gateway_video_frame *gateway_rtc_take_video(gateway_rtc_leg *leg);
void gateway_rtc_release_video(gateway_rtc_leg *leg);
int gateway_rtc_take_keyframe_request(gateway_rtc_leg *leg);
void gateway_rtc_push_pcm(gateway_rtc_leg *leg, const int16_t *pcm, size_t samples);
int gateway_rtc_pop_pcm(gateway_rtc_leg *leg, int16_t pcm[GATEWAY_PCM_SAMPLES]);
unsigned gateway_rtc_drops(const gateway_rtc_leg *leg);
/* Read after gateway_rtc_ended has published completion. */
unsigned gateway_rtc_video_drops(const gateway_rtc_leg *leg);

#endif
