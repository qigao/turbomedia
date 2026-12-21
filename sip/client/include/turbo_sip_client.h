#ifndef TURBO_SIP_CLIENT_H
#define TURBO_SIP_CLIENT_H

#include <sip-agent.h>
#include <sip-registration.h>
#include <turbo_sdp.h>

#if defined(_WIN32) && defined(TURBO_SIP_CLIENT_SHARED)
#if defined(TURBO_SIP_CLIENT_EXPORTS)
#define TURBO_SIP_CLIENT_API __declspec(dllexport)
#else
#define TURBO_SIP_CLIENT_API __declspec(dllimport)
#endif
#else
#define TURBO_SIP_CLIENT_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct turbo_sip_client turbo_sip_client_t;
typedef struct turbo_sip_call turbo_sip_call_t;

typedef enum turbo_sip_call_state {
    TURBO_SIP_CALL_DIALING,
    TURBO_SIP_CALL_RINGING,
    TURBO_SIP_CALL_INCOMING,
    TURBO_SIP_CALL_ANSWERING,
    TURBO_SIP_CALL_ACTIVE,
    TURBO_SIP_CALL_ENDING,
    TURBO_SIP_CALL_ENDED
} turbo_sip_call_state_t;

typedef enum turbo_sip_event_type {
    TURBO_SIP_REGISTRATION,
    TURBO_SIP_CALL_CHANGED,
    TURBO_SIP_MESSAGE_RECEIVED,
    TURBO_SIP_MESSAGE_RESULT
} turbo_sip_event_type_t;

typedef enum turbo_sip_packet_kind {
    TURBO_SIP_RTP,
    TURBO_SIP_RTCP
} turbo_sip_packet_kind_t;

typedef struct turbo_sip_event {
    turbo_sip_event_type_t type;
    turbo_sip_call_t* call;
    turbo_sip_call_state_t call_state;
    sip_registration_status_t registration;
    int sip_code;
    int error;
    vstr from;
    vstr content_type;
    vstr body;
} turbo_sip_event_t;

typedef struct turbo_sip_signaling {
    struct sip_transport_t request;
    /* Addresses and bytes are borrowed through return. Route replies using
     * the received parameters from the top Via. */
    int (*reply)(void* context, const vstr* protocol, const vstr* sent_by, const vstr* received,
                 int rport, const void* packet, int bytes);
    void* context;
} turbo_sip_signaling_t;

typedef struct turbo_sip_media {
    /* Fill port, connection address and optional ICE attributes in the
     * initialized RTP/AVP or SDES RTP/SAVP section. Preserve its profile
     * and codec list.
     * On error clean up allocations made during this callback. */
    int (*prepare)(void* context, turbo_sip_call_t* call, int offerer, sdp_media_t* local);
    /* Apply negotiated endpoints after SIP establishment. Copy fields
     * needed after return. The transport can return -EAGAIN from send
     * while connectivity checks progress. */
    int (*start)(void* context, turbo_sip_call_t* call,
                 const sdp_media_t* local, const sdp_media_t* remote);
    /* The transport receives plaintext RTP/RTCP and applies any protection. */
    int (*send)(void* context, turbo_sip_call_t* call, turbo_sip_packet_kind_t kind,
                const void* packet, size_t bytes);
    /* Matches each successful prepare, including failed or rejected calls.
     * Stop using the call handle before returning. */
    void (*close)(void* context, turbo_sip_call_t* call);
    void* context;
} turbo_sip_media_t;

typedef struct turbo_sip_client_config {
    const char* address_of_record;
    const char* registrar;    /* Optional for direct calls. */
    const char* contact;      /* Optional explicit local Contact header value. */
    const char* username;     /* Both credentials are optional. */
    const char* password;
    unsigned expires_seconds; /* Default 300 when registrar is set. */
    const char* audio_codec;  /* "pcmu" (default), "pcma", "g711" (both), or "opus". */
    turbo_sip_signaling_t signaling;
    turbo_sip_media_t media;  /* May be empty for registration and messaging only. */
    void (*on_event)(void* context, const turbo_sip_event_t* event);
    void (*on_pcm)(void* context, turbo_sip_call_t* call, const int16_t* samples, size_t count);
    void* context;
} turbo_sip_client_config_t;

/* One client owns one account and bounded SIP transactions. The default
 * call capacity is one. A trunk host may opt in to multiple call handles.
 * All calls and callbacks run on a single application owner. Callbacks borrow
 * their inputs and must not reenter the client. Configuration strings are
 * copied. Callback contexts are borrowed through destroy. */
TURBO_SIP_CLIENT_API turbo_sip_client_t* turbo_sip_client_create(const turbo_sip_client_config_t* config);
/* Closes media, cancels local timers and releases all handles. Use hangup and
 * unregister first, and poll to their final events, for peer-visible shutdown. */
TURBO_SIP_CLIENT_API void turbo_sip_client_destroy(turbo_sip_client_t* client);

/* Drive timers and registration with nondecreasing monotonic milliseconds.
 * Poll at least once before starting work. Zero means success and negative
 * values describe local errors. SIP outcomes are delivered in events. */
TURBO_SIP_CLIENT_API int turbo_sip_client_poll(turbo_sip_client_t* client, uint64_t now_ms);
/* Optional policy for a trunk user agent. Set after the first poll with no
 * live or unreleased calls. Accept an initial INVITE with 0 or reject it
 * with a 4xx–6xx status. The borrowed user is the Request-URI username.
 * The callback uses config.context and cannot reenter the client. */
enum { TURBO_SIP_CLIENT_MAX_CALLS = 8 };
typedef int (*turbo_sip_incoming_admit_t)(void* context, vstr user);
TURBO_SIP_CLIENT_API int turbo_sip_client_set_call_policy(turbo_sip_client_t* client,
    unsigned capacity, turbo_sip_incoming_admit_t admit_incoming);
/* Opt in to RFC 4733 telephone-event/8000 on G.711 calls after the first poll
 * and before a call exists. The callback uses config.context, borrows call,
 * and cannot reenter the client. NULL disables DTMF on subsequent calls. */
typedef void (*turbo_sip_dtmf_handler_t)(void* context, turbo_sip_call_t* call, char digit);
TURBO_SIP_CLIENT_API int turbo_sip_client_set_dtmf_handler(turbo_sip_client_t* client,
                                                          turbo_sip_dtmf_handler_t handler);
/* Optional video SDP for an externally owned RTP/RTCP leg. Callbacks use
 * config.context and borrow their arguments. Set after poll with no calls.
 * prepare leaves local->port zero for an audio-only call. An incoming offer's
 * video section is supplied if present. apply validates both sections before
 * incoming 200 or outgoing activation. Audio media.close also closes video. */
typedef struct turbo_sip_video {
    int (*prepare)(void* context, turbo_sip_call_t* call, int offerer,
                   const sdp_media_t* remote, sdp_media_t* local);
    int (*apply)(void* context, turbo_sip_call_t* call,
                 const sdp_media_t* local, const sdp_media_t* remote);
} turbo_sip_video_t;
TURBO_SIP_CLIENT_API int turbo_sip_client_set_video(turbo_sip_client_t* client,
                                                    const turbo_sip_video_t* video);
/* Require SDES AES_CM_128_HMAC_SHA1_80 for initial audio/video SDP. Set
 * after stream reply setup with no calls. The application must authenticate
 * its TLS peer and route all signaling through that connection. The install
 * callback uses config.context and borrows each direction's 16-byte key
 * and 14-byte salt packed in that order. Return zero after configuring SRTP/SRTCP, or a negative
 * error. Installed media is released by the existing media.close callback. */
enum { TURBO_SIP_SDES_KEY_BYTES = 30 };
typedef int (*turbo_sip_sdes_install_t)(void* context, turbo_sip_call_t* call,
    sdp_media_type_t media, const uint8_t local[TURBO_SIP_SDES_KEY_BYTES],
    const uint8_t remote[TURBO_SIP_SDES_KEY_BYTES]);
TURBO_SIP_CLIENT_API int turbo_sip_client_require_sdes(turbo_sip_client_t* client,
                                                      turbo_sip_sdes_install_t install);
/* Accept a complete UDP message from a peer admitted by the application.
 * For requests, peer_address/peer_port supply the observed Via mapping. */
TURBO_SIP_CLIENT_API int turbo_sip_client_input(
    turbo_sip_client_t* client, const void* packet, size_t bytes,
    const char* peer_address, uint16_t peer_port);

/* Establish reliable-transport response routing after the first poll and
 * before any stream input. The callback borrows bytes through return and
 * returns zero on admission or a negative transport error. */
typedef int (*turbo_sip_stream_reply_t)(void* context, uint64_t route, const void* packet, size_t bytes);
TURBO_SIP_CLIENT_API int turbo_sip_client_set_stream_reply(turbo_sip_client_t* client,
    turbo_sip_stream_reply_t reply);
/* Consume exactly one framed SIP message from an admitted reliable peer.
 * A nonzero route identifies the connection for all replies to a new request.
 * Keep each route unique across closed and replacement connections. */
TURBO_SIP_CLIENT_API int turbo_sip_client_input_stream(turbo_sip_client_t* client,
    const void* packet, size_t bytes, const char* peer_address, uint64_t route);

TURBO_SIP_CLIENT_API int turbo_sip_client_register(turbo_sip_client_t* client);
TURBO_SIP_CLIENT_API int turbo_sip_client_unregister(turbo_sip_client_t* client);
/* One outbound MESSAGE at a time. The body is copied before return. */
TURBO_SIP_CLIENT_API int turbo_sip_client_message(
    turbo_sip_client_t* client, const char* target,
    const char* content_type, const void* body, size_t bytes);

/* The owner releases each ended handle to admit the next call. Incoming
 * handles are delivered in the INCOMING event. */
TURBO_SIP_CLIENT_API int turbo_sip_client_dial(
    turbo_sip_client_t* client, const char* target, turbo_sip_call_t** out);
TURBO_SIP_CLIENT_API int turbo_sip_call_answer(turbo_sip_call_t* call);
/* Decline an incoming call, cancel an outbound INVITE, or send BYE. */
TURBO_SIP_CLIENT_API int turbo_sip_call_hangup(turbo_sip_call_t* call);
TURBO_SIP_CLIENT_API int turbo_sip_call_release(turbo_sip_call_t* call);

typedef struct turbo_sip_caller_id {
    vstr number;
    vstr name;
    int restricted;
} turbo_sip_caller_id_t;

/* Read the initial INVITE identity inside the INCOMING callback. The views
 * borrow message storage through callback return. Pass trust_asserted only
 * for a peer admitted to the application's asserted-identity trust domain.
 * On success either field may be empty. A restricted identity has no views.
 * Returns -EINVAL outside the callback or for invalid arguments. */
TURBO_SIP_CLIENT_API int turbo_sip_call_caller_id(const turbo_sip_call_t* call,
                                                 int trust_asserted, turbo_sip_caller_id_t* caller);

/* One 20-ms interleaved PCM frame. G.711 uses 8000 Hz/mono and Opus uses
 * 48000 Hz/stereo. A frame handed to media.send advances RTP time even
 * if transport admission fails. */
TURBO_SIP_CLIENT_API int turbo_sip_call_send_pcm(
    turbo_sip_call_t* call, const int16_t* samples, size_t count);
/* Admit one DTMF digit (0–9, *, #, A–D) on negotiated telephone-event.
 * poll sends the event and its final repeats. During this event the client
 * consumes submitted PCM without sending audio on the same RTP clock.
 * Returns -EAGAIN while a previous digit or its inter-digit gap is active. */
TURBO_SIP_CLIENT_API int turbo_sip_call_send_dtmf(turbo_sip_call_t* call, char digit);
/* Deliver RTP or RTCP from the admitted media peer on the owner, after
 * authenticating and decrypting it when SDES is enabled. */
TURBO_SIP_CLIENT_API int turbo_sip_call_input_media(
    turbo_sip_call_t* call, turbo_sip_packet_kind_t kind, const void* packet, size_t bytes);

#ifdef __cplusplus
}
#endif
#endif
