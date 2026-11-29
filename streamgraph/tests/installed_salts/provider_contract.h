#ifndef TM_TEST_REAL_COMPONENT_PROVIDER_H
#define TM_TEST_REAL_COMPONENT_PROVIDER_H

#include <cmeta/service_host_provider_abi.h>

/* Test-owned typed ABI consumed from the *installed* Salts SDK.
 * No copied Salts fixture or private Plugin descriptor. */
#if defined(TM_TEST_FFMPEG_DSO)
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include <cnet/cnet.h>
#include <turbo_streamgraph_ffmpeg_async.h>
#include <turbo_streamgraph_ffmpeg_delayed.h>

/* Test-only Salts Component Provider envelope over the ACTUAL installed
 * tm_ffa_decoder object. All storage is borrowed only during the call.
 * The Portal/Client lifetimes are owned by the fixed Media Owner. */
typedef struct tm_test_decode_request {
    size_t size;
    const uint8_t *packet;
    size_t packet_size;
    uint64_t instance_id; /* zero selects the legacy M14 fixture */
    tm_pc_portal *portal;
    tm_pc_ticket_v1 ticket;
    cnet_client *wake_client;
} tm_test_decode_request;
typedef struct tm_test_take_request {
    size_t size;
    tm_pc_ticket_v1 ticket;
    uint64_t instance_id;
    uint8_t *luma;
    size_t capacity;
    size_t *out_bytes;
} tm_test_take_request;
typedef struct tm_test_instance_request {
    size_t size;
    uint64_t instance_id;
    uint64_t provider_generation;
} tm_test_instance_request;
/* Linux installed-SDK-only typed CMeta envelope for the real bounded
 * MPEG-2 delayed Provider. Per-operation buffers are copied by tm_ffd_submit;
 * the decode worker stays within the live Salts Generation Scope. */
typedef struct tm_test_delayed_packet_request {
    size_t size;
    uint64_t instance_id,provider_generation;
    tm_ffd_packet_v1 packet;
} tm_test_delayed_packet_request;
/* Optional test-only pre-Codec barrier. The Host keeps this storage
 * and the real Salts Generation Scope alive until the DSO caller joins.
 * Entry is signalled only after the original Instance becomes active. */
typedef struct tm_test_delayed_step_gate {
    _Atomic unsigned entered,release,exited;
} tm_test_delayed_step_gate;
typedef struct tm_test_delayed_step_request {
    size_t size;
    uint64_t instance_id,provider_generation;
    tm_pc_portal *portal;
    tm_pc_ticket_v1 ticket;
    cnet_client *wake_client;
    tm_test_delayed_step_gate *test_gate; /* borrowed, opt-in test only */
} tm_test_delayed_step_request;
typedef struct tm_test_delayed_take_request {
    size_t size;
    uint64_t instance_id,provider_generation;
    tm_pc_ticket_v1 ticket;
    uint8_t *luma;
    size_t capacity;
    size_t *out_bytes;
    int64_t *out_pts;
} tm_test_delayed_take_request;
typedef struct tm_test_delayed_stats_request {
    size_t size;
    uint64_t instance_id,provider_generation;
    tm_ffd_stats_v1 *out;
} tm_test_delayed_stats_request;
/* ACE admits only fully reflected borrowed-service contracts. Each request
 * has its own exact const-object pointer identity, never an untyped void*
 * descriptor or an alias of a retired ABI. */
static const cmeta_type_identity tm_test_instance_request_identity = CMETA_TYPE_ID_ATOM_INIT("turbomedia.test.tm_test_instance_request.v1");
static const cmeta_type_identity tm_test_instance_request_const_identity = CMETA_TYPE_ID_CONST_INIT(&tm_test_instance_request_identity);
static const cmeta_type_identity tm_test_instance_request_pointer_identity = CMETA_TYPE_ID_POINTER_INIT(&tm_test_instance_request_const_identity);
static const cmeta_type_desc tm_test_instance_request_const_type = {
    "const tm_test_instance_request", sizeof(tm_test_instance_request), CMETA_ALIGNOF(tm_test_instance_request),
    CMETA_T_OBJECT, NULL, NULL, &tm_test_instance_request_const_identity
};
static const cmeta_type_desc tm_test_instance_request_pointer_type = {
    "const tm_test_instance_request *", sizeof(const tm_test_instance_request *), CMETA_ALIGNOF(const tm_test_instance_request *),
    CMETA_T_POINTER, &tm_test_instance_request_const_type, NULL, &tm_test_instance_request_pointer_identity
};

static const cmeta_type_identity tm_test_decode_request_identity = CMETA_TYPE_ID_ATOM_INIT("turbomedia.test.tm_test_decode_request.v1");
static const cmeta_type_identity tm_test_decode_request_const_identity = CMETA_TYPE_ID_CONST_INIT(&tm_test_decode_request_identity);
static const cmeta_type_identity tm_test_decode_request_pointer_identity = CMETA_TYPE_ID_POINTER_INIT(&tm_test_decode_request_const_identity);
static const cmeta_type_desc tm_test_decode_request_const_type = {
    "const tm_test_decode_request", sizeof(tm_test_decode_request), CMETA_ALIGNOF(tm_test_decode_request),
    CMETA_T_OBJECT, NULL, NULL, &tm_test_decode_request_const_identity
};
static const cmeta_type_desc tm_test_decode_request_pointer_type = {
    "const tm_test_decode_request *", sizeof(const tm_test_decode_request *), CMETA_ALIGNOF(const tm_test_decode_request *),
    CMETA_T_POINTER, &tm_test_decode_request_const_type, NULL, &tm_test_decode_request_pointer_identity
};

static const cmeta_type_identity tm_test_take_request_identity = CMETA_TYPE_ID_ATOM_INIT("turbomedia.test.tm_test_take_request.v1");
static const cmeta_type_identity tm_test_take_request_const_identity = CMETA_TYPE_ID_CONST_INIT(&tm_test_take_request_identity);
static const cmeta_type_identity tm_test_take_request_pointer_identity = CMETA_TYPE_ID_POINTER_INIT(&tm_test_take_request_const_identity);
static const cmeta_type_desc tm_test_take_request_const_type = {
    "const tm_test_take_request", sizeof(tm_test_take_request), CMETA_ALIGNOF(tm_test_take_request),
    CMETA_T_OBJECT, NULL, NULL, &tm_test_take_request_const_identity
};
static const cmeta_type_desc tm_test_take_request_pointer_type = {
    "const tm_test_take_request *", sizeof(const tm_test_take_request *), CMETA_ALIGNOF(const tm_test_take_request *),
    CMETA_T_POINTER, &tm_test_take_request_const_type, NULL, &tm_test_take_request_pointer_identity
};

static const cmeta_type_identity tm_test_delayed_packet_request_identity = CMETA_TYPE_ID_ATOM_INIT("turbomedia.test.tm_test_delayed_packet_request.v1");
static const cmeta_type_identity tm_test_delayed_packet_request_const_identity = CMETA_TYPE_ID_CONST_INIT(&tm_test_delayed_packet_request_identity);
static const cmeta_type_identity tm_test_delayed_packet_request_pointer_identity = CMETA_TYPE_ID_POINTER_INIT(&tm_test_delayed_packet_request_const_identity);
static const cmeta_type_desc tm_test_delayed_packet_request_const_type = {
    "const tm_test_delayed_packet_request", sizeof(tm_test_delayed_packet_request), CMETA_ALIGNOF(tm_test_delayed_packet_request),
    CMETA_T_OBJECT, NULL, NULL, &tm_test_delayed_packet_request_const_identity
};
static const cmeta_type_desc tm_test_delayed_packet_request_pointer_type = {
    "const tm_test_delayed_packet_request *", sizeof(const tm_test_delayed_packet_request *), CMETA_ALIGNOF(const tm_test_delayed_packet_request *),
    CMETA_T_POINTER, &tm_test_delayed_packet_request_const_type, NULL, &tm_test_delayed_packet_request_pointer_identity
};

static const cmeta_type_identity tm_test_delayed_step_request_identity = CMETA_TYPE_ID_ATOM_INIT("turbomedia.test.tm_test_delayed_step_request.v1");
static const cmeta_type_identity tm_test_delayed_step_request_const_identity = CMETA_TYPE_ID_CONST_INIT(&tm_test_delayed_step_request_identity);
static const cmeta_type_identity tm_test_delayed_step_request_pointer_identity = CMETA_TYPE_ID_POINTER_INIT(&tm_test_delayed_step_request_const_identity);
static const cmeta_type_desc tm_test_delayed_step_request_const_type = {
    "const tm_test_delayed_step_request", sizeof(tm_test_delayed_step_request), CMETA_ALIGNOF(tm_test_delayed_step_request),
    CMETA_T_OBJECT, NULL, NULL, &tm_test_delayed_step_request_const_identity
};
static const cmeta_type_desc tm_test_delayed_step_request_pointer_type = {
    "const tm_test_delayed_step_request *", sizeof(const tm_test_delayed_step_request *), CMETA_ALIGNOF(const tm_test_delayed_step_request *),
    CMETA_T_POINTER, &tm_test_delayed_step_request_const_type, NULL, &tm_test_delayed_step_request_pointer_identity
};

static const cmeta_type_identity tm_test_delayed_take_request_identity = CMETA_TYPE_ID_ATOM_INIT("turbomedia.test.tm_test_delayed_take_request.v1");
static const cmeta_type_identity tm_test_delayed_take_request_const_identity = CMETA_TYPE_ID_CONST_INIT(&tm_test_delayed_take_request_identity);
static const cmeta_type_identity tm_test_delayed_take_request_pointer_identity = CMETA_TYPE_ID_POINTER_INIT(&tm_test_delayed_take_request_const_identity);
static const cmeta_type_desc tm_test_delayed_take_request_const_type = {
    "const tm_test_delayed_take_request", sizeof(tm_test_delayed_take_request), CMETA_ALIGNOF(tm_test_delayed_take_request),
    CMETA_T_OBJECT, NULL, NULL, &tm_test_delayed_take_request_const_identity
};
static const cmeta_type_desc tm_test_delayed_take_request_pointer_type = {
    "const tm_test_delayed_take_request *", sizeof(const tm_test_delayed_take_request *), CMETA_ALIGNOF(const tm_test_delayed_take_request *),
    CMETA_T_POINTER, &tm_test_delayed_take_request_const_type, NULL, &tm_test_delayed_take_request_pointer_identity
};

static const cmeta_type_identity tm_test_delayed_stats_request_identity = CMETA_TYPE_ID_ATOM_INIT("turbomedia.test.tm_test_delayed_stats_request.v1");
static const cmeta_type_identity tm_test_delayed_stats_request_const_identity = CMETA_TYPE_ID_CONST_INIT(&tm_test_delayed_stats_request_identity);
static const cmeta_type_identity tm_test_delayed_stats_request_pointer_identity = CMETA_TYPE_ID_POINTER_INIT(&tm_test_delayed_stats_request_const_identity);
static const cmeta_type_desc tm_test_delayed_stats_request_const_type = {
    "const tm_test_delayed_stats_request", sizeof(tm_test_delayed_stats_request), CMETA_ALIGNOF(tm_test_delayed_stats_request),
    CMETA_T_OBJECT, NULL, NULL, &tm_test_delayed_stats_request_const_identity
};
static const cmeta_type_desc tm_test_delayed_stats_request_pointer_type = {
    "const tm_test_delayed_stats_request *", sizeof(const tm_test_delayed_stats_request *), CMETA_ALIGNOF(const tm_test_delayed_stats_request *),
    CMETA_T_POINTER, &tm_test_delayed_stats_request_const_type, NULL, &tm_test_delayed_stats_request_pointer_identity
};

#define TM_TEST_PROVIDER_FFMPEG_METHOD(X, I) \
    X(I, FR1, int, create_instance, value, &cmeta_type_int, CMETA_ABI_SCALAR, CMETA_RESULT_VALUE, (const tm_test_instance_request *, request, CMETA_PARAM_IN | CMETA_PARAM_BORROWED, &tm_test_instance_request_pointer_type, CMETA_ABI_OBJECT_POINTER)) \
    X(I, FR1, int, destroy_instance, value, &cmeta_type_int, CMETA_ABI_SCALAR, CMETA_RESULT_VALUE, (const tm_test_instance_request *, request, CMETA_PARAM_IN | CMETA_PARAM_BORROWED, &tm_test_instance_request_pointer_type, CMETA_ABI_OBJECT_POINTER)) \
    X(I, FR1, int, cancel_instance, value, &cmeta_type_int, CMETA_ABI_SCALAR, CMETA_RESULT_VALUE, (const tm_test_instance_request *, request, CMETA_PARAM_IN | CMETA_PARAM_BORROWED, &tm_test_instance_request_pointer_type, CMETA_ABI_OBJECT_POINTER)) \
    X(I, FR1, int, run_decode, value, &cmeta_type_int, CMETA_ABI_SCALAR, CMETA_RESULT_VALUE, (const tm_test_decode_request *, request, CMETA_PARAM_IN | CMETA_PARAM_BORROWED, &tm_test_decode_request_pointer_type, CMETA_ABI_OBJECT_POINTER)) \
    X(I, FR1, int, run_eof, value, &cmeta_type_int, CMETA_ABI_SCALAR, CMETA_RESULT_VALUE, (const tm_test_decode_request *, request, CMETA_PARAM_IN | CMETA_PARAM_BORROWED, &tm_test_decode_request_pointer_type, CMETA_ABI_OBJECT_POINTER)) \
    X(I, FR1, int, take_luma, value, &cmeta_type_int, CMETA_ABI_SCALAR, CMETA_RESULT_VALUE, (const tm_test_take_request *, request, CMETA_PARAM_IN | CMETA_PARAM_BORROWED, &tm_test_take_request_pointer_type, CMETA_ABI_OBJECT_POINTER)) \
    X(I, FR1, int, create_delayed, value, &cmeta_type_int, CMETA_ABI_SCALAR, CMETA_RESULT_VALUE, (const tm_test_instance_request *, request, CMETA_PARAM_IN | CMETA_PARAM_BORROWED, &tm_test_instance_request_pointer_type, CMETA_ABI_OBJECT_POINTER)) \
    X(I, FR1, int, destroy_delayed, value, &cmeta_type_int, CMETA_ABI_SCALAR, CMETA_RESULT_VALUE, (const tm_test_instance_request *, request, CMETA_PARAM_IN | CMETA_PARAM_BORROWED, &tm_test_instance_request_pointer_type, CMETA_ABI_OBJECT_POINTER)) \
    X(I, FR1, int, cancel_delayed, value, &cmeta_type_int, CMETA_ABI_SCALAR, CMETA_RESULT_VALUE, (const tm_test_instance_request *, request, CMETA_PARAM_IN | CMETA_PARAM_BORROWED, &tm_test_instance_request_pointer_type, CMETA_ABI_OBJECT_POINTER)) \
    X(I, FR1, int, finish_delayed, value, &cmeta_type_int, CMETA_ABI_SCALAR, CMETA_RESULT_VALUE, (const tm_test_instance_request *, request, CMETA_PARAM_IN | CMETA_PARAM_BORROWED, &tm_test_instance_request_pointer_type, CMETA_ABI_OBJECT_POINTER)) \
    X(I, FR1, int, submit_delayed, value, &cmeta_type_int, CMETA_ABI_SCALAR, CMETA_RESULT_VALUE, (const tm_test_delayed_packet_request *, request, CMETA_PARAM_IN | CMETA_PARAM_BORROWED, &tm_test_delayed_packet_request_pointer_type, CMETA_ABI_OBJECT_POINTER)) \
    X(I, FR1, int, step_delayed, value, &cmeta_type_int, CMETA_ABI_SCALAR, CMETA_RESULT_VALUE, (const tm_test_delayed_step_request *, request, CMETA_PARAM_IN | CMETA_PARAM_BORROWED, &tm_test_delayed_step_request_pointer_type, CMETA_ABI_OBJECT_POINTER)) \
    X(I, FR1, int, take_delayed, value, &cmeta_type_int, CMETA_ABI_SCALAR, CMETA_RESULT_VALUE, (const tm_test_delayed_take_request *, request, CMETA_PARAM_IN | CMETA_PARAM_BORROWED, &tm_test_delayed_take_request_pointer_type, CMETA_ABI_OBJECT_POINTER)) \
    X(I, FR1, int, stats_delayed, value, &cmeta_type_int, CMETA_ABI_SCALAR, CMETA_RESULT_VALUE, (const tm_test_delayed_stats_request *, request, CMETA_PARAM_IN | CMETA_PARAM_BORROWED, &tm_test_delayed_stats_request_pointer_type, CMETA_ABI_OBJECT_POINTER)) \
    X(I, FR0, int, finish_decode, value, &cmeta_type_int, CMETA_ABI_SCALAR, CMETA_RESULT_VALUE) \
    X(I, FR0, int, wake_status, value, &cmeta_type_int, CMETA_ABI_SCALAR, CMETA_RESULT_VALUE)
#else
#define TM_TEST_PROVIDER_FFMPEG_METHOD(X, I)
#endif

#define TM_TEST_PROVIDER_METHODS(X, I) \
    X(I, FR0, int, get, value, &cmeta_type_int, CMETA_ABI_SCALAR, CMETA_RESULT_VALUE) \
    X(I, FR0, int, entered, value, &cmeta_type_int, CMETA_ABI_SCALAR, CMETA_RESULT_VALUE) \
    X(I, FR0, int, release, value, &cmeta_type_int, CMETA_ABI_SCALAR, CMETA_RESULT_VALUE) \
    TM_TEST_PROVIDER_FFMPEG_METHOD(X, I)

CMETA_INTERFACE(tm_test_provider, TM_TEST_PROVIDER_METHODS);
CMETA_OBJECT_INTERFACE_ADAPTER(tm_test_provider);

#define TM_TEST_PROVIDER_EXPORT_ID "tm.streamgraph.test.provider"
#endif
