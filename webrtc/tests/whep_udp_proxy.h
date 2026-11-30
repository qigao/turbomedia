#ifndef TURBO_MEDIA_TEST_WHEP_UDP_PROXY_H
#define TURBO_MEDIA_TEST_WHEP_UDP_PROXY_H

#include <stdint.h>

/* Private fixture; native socket and thread ownership stay in its
 * translation unit, independent of SDP and media implementation. */
typedef struct rtc_whep_proxy_s rtc_whep_proxy_t;
enum { RTC_WHEP_MIN_RTT_MS = 150 };
rtc_whep_proxy_t *rtc_whep_proxy_create(void);
uint16_t rtc_whep_proxy_port(const rtc_whep_proxy_t *proxy);
int rtc_whep_proxy_start(rtc_whep_proxy_t *proxy, uint16_t receiver_port,
    uint16_t sender_port);
/* Change the delay for newly received datagrams without changing the
 * selected endpoints. Packets already queued retain their due times. */
void rtc_whep_proxy_set_delay(rtc_whep_proxy_t *proxy, unsigned one_way_ms);
unsigned rtc_whep_proxy_nacks(const rtc_whep_proxy_t *proxy);
int rtc_whep_proxy_failed(const rtc_whep_proxy_t *proxy);
void rtc_whep_proxy_destroy(rtc_whep_proxy_t *proxy);

#endif
