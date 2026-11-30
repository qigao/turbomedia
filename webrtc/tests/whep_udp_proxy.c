#include "whep_udp_proxy.h"
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#include <core/clock.h>
#include <threads/threads.h>
#include <stdatomic.h>
#include <stdlib.h>

/* A single loopback socket forwards opaque packets between the two
 * actual ICE endpoints. Only their advertised candidate port changes.
 * STUN authentication, DTLS and SRTP remain completely end-to-end.
 * FIFO entries use the delay in effect at admission; a delay transition
 * never changes a queued datagram's due time. Bursts do not serialize
 * into a sum of per-packet sleeps. Test-only, bounded storage. */
enum { RTC_WHEP_ONE_WAY_MS = 75, RTC_WHEP_PROXY_CAPACITY = 64,
       RTC_WHEP_PROXY_BYTES = 2048 };
#ifdef _WIN32
typedef SOCKET rtc_whep_socket_t;
typedef int rtc_whep_socklen_t;
#define RTC_WHEP_INVALID_SOCKET INVALID_SOCKET
#define rtc_whep_socket_close closesocket
#else
typedef int rtc_whep_socket_t;
typedef socklen_t rtc_whep_socklen_t;
#define RTC_WHEP_INVALID_SOCKET (-1)
#define rtc_whep_socket_close close
#endif

typedef struct {
    struct sockaddr_in destination;
    uint64_t due_ms;
    size_t len;
    uint8_t bytes[RTC_WHEP_PROXY_BYTES];
} rtc_whep_proxy_packet_t;

struct rtc_whep_proxy_s {
    rtc_whep_socket_t socket;
    sync_thread_t thread;
    uint16_t port;
    uint16_t receiver_port;
    uint16_t sender_port;
    atomic_int stop;
    atomic_int failed;
    atomic_uint nacks;
    atomic_uint one_way_ms;
    rtc_whep_proxy_packet_t pending[RTC_WHEP_PROXY_CAPACITY];
};

static void rtc_whep_proxy_run(void *arg) {
    rtc_whep_proxy_t *proxy = arg;
    unsigned head = 0, count = 0;
    while (!atomic_load_explicit(&proxy->stop, memory_order_acquire)) {
        const uint64_t now = monotonic_ms();
        while (count && proxy->pending[head].due_ms <= now) {
            const rtc_whep_proxy_packet_t *pkt = &proxy->pending[head];
#ifdef _WIN32
            const int sent = sendto(proxy->socket, (const char *)pkt->bytes,
                (int)pkt->len, 0, (const struct sockaddr *)&pkt->destination,
                (int)sizeof(pkt->destination));
#else
            const ssize_t sent = sendto(proxy->socket, pkt->bytes, pkt->len, 0,
                (const struct sockaddr *)&pkt->destination, sizeof(pkt->destination));
#endif
            if (sent < 0 || (size_t)sent != pkt->len) goto failed;
            head = (head + 1u) % RTC_WHEP_PROXY_CAPACITY;
            --count;
        }
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(proxy->socket, &readable);
        struct timeval timeout = {0, 5000};
#ifdef _WIN32
        const int ready = select(0, &readable, NULL, NULL, &timeout);
#else
        const int ready = select(proxy->socket + 1, &readable, NULL, NULL, &timeout);
#endif
        if (ready < 0) goto failed;
        if (!ready) continue;
        if (count == RTC_WHEP_PROXY_CAPACITY) goto failed;
        rtc_whep_proxy_packet_t *pkt =
            &proxy->pending[(head + count) % RTC_WHEP_PROXY_CAPACITY];
        struct sockaddr_in source = {0};
        rtc_whep_socklen_t source_len = (rtc_whep_socklen_t)sizeof(source);
#ifdef _WIN32
        const int received = recvfrom(proxy->socket, (char *)pkt->bytes,
            (int)sizeof(pkt->bytes), 0, (struct sockaddr *)&source, &source_len);
#else
        const ssize_t received = recvfrom(proxy->socket, pkt->bytes,
            sizeof(pkt->bytes), 0, (struct sockaddr *)&source, &source_len);
#endif
        if (received <= 0 || source.sin_family != AF_INET ||
            source.sin_addr.s_addr != htonl(INADDR_LOOPBACK)) goto failed;
        const uint16_t source_port = ntohs(source.sin_port);
        pkt->destination = source;
        if (source_port == proxy->receiver_port) {
            pkt->destination.sin_port = htons(proxy->sender_port);
            /* The SRTCP common header stays in cleartext. Count requests
             * on the actual return wire, not inferred missing packets. */
            if (received >= 12 && pkt->bytes[1] == 205u &&
                (pkt->bytes[0] & 0xdfu) == 0x81u)
                atomic_fetch_add_explicit(&proxy->nacks, 1u, memory_order_release);
        } else if (source_port == proxy->sender_port) {
            pkt->destination.sin_port = htons(proxy->receiver_port);
        } else goto failed;
        pkt->len = (size_t)received;
        pkt->due_ms = monotonic_ms() +
            atomic_load_explicit(&proxy->one_way_ms, memory_order_acquire);
        ++count;
    }
    return;
failed:
    atomic_store_explicit(&proxy->failed, 1, memory_order_release);
}

rtc_whep_proxy_t *rtc_whep_proxy_create(void) {
#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return NULL;
#endif
    rtc_whep_proxy_t *proxy = calloc(1, sizeof(*proxy));
    if (!proxy) goto failed;
    proxy->socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (proxy->socket == RTC_WHEP_INVALID_SOCKET) goto failed;
    struct sockaddr_in address = {0};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    rtc_whep_socklen_t size = (rtc_whep_socklen_t)sizeof(address);
    if (bind(proxy->socket, (const struct sockaddr *)&address, size) != 0 ||
        getsockname(proxy->socket, (struct sockaddr *)&address, &size) != 0) {
        rtc_whep_socket_close(proxy->socket);
        goto failed;
    }
    proxy->port = ntohs(address.sin_port);
    atomic_init(&proxy->stop, 0);
    atomic_init(&proxy->failed, 0);
    atomic_init(&proxy->nacks, 0u);
    atomic_init(&proxy->one_way_ms, RTC_WHEP_ONE_WAY_MS);
    return proxy;
failed:
    free(proxy);
#ifdef _WIN32
    WSACleanup();
#endif
    return NULL;
}

uint16_t rtc_whep_proxy_port(const rtc_whep_proxy_t *proxy) {
    return proxy->port;
}

int rtc_whep_proxy_start(rtc_whep_proxy_t *proxy, uint16_t receiver_port,
    uint16_t sender_port) {
    if (!receiver_port || !sender_port || receiver_port == sender_port) return -1;
    proxy->receiver_port = receiver_port;
    proxy->sender_port = sender_port;
    return sync_thread_create(&proxy->thread, rtc_whep_proxy_run, proxy);
}

void rtc_whep_proxy_set_delay(rtc_whep_proxy_t *proxy, unsigned one_way_ms) {
    atomic_store_explicit(&proxy->one_way_ms, one_way_ms, memory_order_release);
}

unsigned rtc_whep_proxy_nacks(const rtc_whep_proxy_t *proxy) {
    return atomic_load_explicit(&proxy->nacks, memory_order_acquire);
}

int rtc_whep_proxy_failed(const rtc_whep_proxy_t *proxy) {
    return atomic_load_explicit(&proxy->failed, memory_order_acquire);
}

void rtc_whep_proxy_destroy(rtc_whep_proxy_t *proxy) {
    if (!proxy) return;
    atomic_store_explicit(&proxy->stop, 1, memory_order_release);
    if (proxy->thread) {
        sync_thread_join(&proxy->thread);
        sync_thread_destroy(&proxy->thread);
    }
    rtc_whep_socket_close(proxy->socket);
    free(proxy);
#ifdef _WIN32
    WSACleanup();
#endif
}

