#include "decoder_contract.h"
#include <turbo_streamgraph_ffmpeg_async.h>
#include <libavcodec/avcodec.h>
#include <libavutil/pixfmt.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>

#if TM_TEST_GENERATION == 101
#define TM_PLUGIN_ID "turbomedia.test.decoder.n"
#define TM_LEVEL 47u
#elif TM_TEST_GENERATION == 102
#define TM_PLUGIN_ID "turbomedia.test.decoder.n1"
#define TM_LEVEL 161u
#else
#error Explicit test generation required
#endif

enum { WIDTH=16, HEIGHT=16, LUMA=WIDTH*HEIGHT, MAX_PACKET=65536 };
typedef struct codec_fixture {
    AVCodecContext *ctx;
    AVFrame *frame;
    AVPacket *packet;
    uint64_t pts;
} codec_fixture;
static void encoder_init(codec_fixture *e) {
    const AVCodec *codec=avcodec_find_encoder(AV_CODEC_ID_MJPEG);
    assert(codec!=NULL);
    e->ctx=avcodec_alloc_context3(codec);
    assert(e->ctx);
    e->ctx->width=WIDTH;e->ctx->height=HEIGHT;
    e->ctx->time_base=(AVRational){1,30};
    e->ctx->pix_fmt=AV_PIX_FMT_YUVJ420P;
    e->ctx->color_range=AVCOL_RANGE_JPEG;
    e->ctx->thread_count=1;
    assert(avcodec_open2(e->ctx,codec,NULL)==0);
    e->frame=av_frame_alloc();e->packet=av_packet_alloc();
    assert(e->frame && e->packet);
    e->frame->format=AV_PIX_FMT_YUVJ420P;
    e->frame->width=WIDTH;e->frame->height=HEIGHT;
    assert(av_frame_get_buffer(e->frame,32)==0);
}
static size_t make_packet(codec_fixture *e,uint8_t luma,
                          uint8_t *out,size_t capacity) {
    uint32_t y;
    size_t n;
    assert(av_frame_make_writable(e->frame)==0);
    for(y=0u;y<HEIGHT;++y)
        memset(e->frame->data[0]+(size_t)y*e->frame->linesize[0],luma,WIDTH);
    for(y=0u;y<HEIGHT/2u;++y) {
        memset(e->frame->data[1]+(size_t)y*e->frame->linesize[1],128u,WIDTH/2u);
        memset(e->frame->data[2]+(size_t)y*e->frame->linesize[2],128u,WIDTH/2u);
    }
    e->frame->pts=(int64_t)e->pts++;
    assert(avcodec_send_frame(e->ctx,e->frame)==0);
    assert(avcodec_receive_packet(e->ctx,e->packet)==0);
    n=(size_t)e->packet->size;
    assert(n>0u && n<=capacity);
    memcpy(out,e->packet->data,n);
    av_packet_unref(e->packet);
    return n;
}
static void encoder_destroy(codec_fixture *e) {
    av_frame_free(&e->frame);av_packet_free(&e->packet);
    avcodec_free_context(&e->ctx);
}

typedef struct decoder_state {
    tm_ffa_decoder *decoder;
    tm_pc_portal *portal;
    tm_pc_ticket_v1 ticket;
    uint8_t packet[MAX_PACKET];
    size_t packet_size;
    _Atomic unsigned entered, release;
} decoder_state;

static decoder_state state;
static int generation(void *self) { (void)self; return TM_TEST_GENERATION; }
static int prepare(void *self) {
    decoder_state *s=self;
    tm_ff_config_v1 cfg=TM_FF_CONFIG_V1_INIT;
    tm_pc_config_v1 pc=TM_PC_CONFIG_V1_INIT;
    codec_fixture enc={0};
    assert(s->decoder==NULL && s->portal==NULL);
    cfg.width=WIDTH; cfg.height=HEIGHT; cfg.max_packet_bytes=MAX_PACKET;
    pc.capacity=1u; pc.provider_generation=TM_TEST_GENERATION;
    assert(tm_ffa_create(&cfg,&s->decoder)==TM_FF_OK);
    assert(tm_pc_create(&pc,&s->portal)==TM_PC_OK);
    encoder_init(&enc);
    s->packet_size=make_packet(&enc,TM_LEVEL,s->packet,sizeof(s->packet));
    encoder_destroy(&enc);
    atomic_store(&s->entered,0u);
    atomic_store(&s->release,0u);
    assert(tm_pc_begin(s->portal,TM_TEST_GENERATION,&s->ticket)==TM_PC_OK);
    return 0;
}
static int wake(void *self) {
    decoder_state *s=self;
    atomic_store_explicit(&s->entered,1u,memory_order_release);
    while (!atomic_load_explicit(&s->release,memory_order_acquire)) sched_yield();
    return 0;
}
static int run(void *self) {
    decoder_state *s=self;
    return tm_ffa_run_mjpeg(s->decoder,s->packet,s->packet_size,s->portal,s->ticket,wake,s);
}
static int entered(void *self) {
    decoder_state *s=self;
    return (int)atomic_load_explicit(&s->entered,memory_order_acquire);
}
static int release_wake(void *self) {
    decoder_state *s=self;
    atomic_store_explicit(&s->release,1u,memory_order_release);
    return 0;
}
static int consume(void *self) {
    decoder_state *s=self;
    tm_pc_ticket_v1 taken={0};
    tm_pc_result_v1 result=TM_PC_RESULT_V1_INIT;
    uint8_t pixels[LUMA];
    size_t n=0;
    assert(tm_pc_take(s->portal,&taken,&result)==TM_PC_OK);
    assert(result.correlation==TM_TEST_GENERATION && result.provider_generation==TM_TEST_GENERATION);
    assert(result.outcome==TM_PC_COMPLETED && result.completion_observed==1u);
    assert(result.provider_status==TM_FF_OK);
    assert(tm_ffa_owner_accept(s->decoder,taken)==TM_FF_OK);
    assert(tm_ffa_owner_next_luma(s->decoder,pixels,sizeof(pixels),&n)==TM_EX_SOURCE_FRAME);
    assert(n==LUMA && abs((int)pixels[0]-(int)TM_LEVEL)<=7);
    assert(tm_pc_settle(s->portal,taken)==TM_PC_OK);
    assert(tm_pc_take(s->portal,&taken,&result)!=TM_PC_OK);
    return (int)pixels[0];
}
static int cancel(void *self) {
    decoder_state *s=self;
    assert(tm_pc_request_cancel(s->portal,s->ticket)==TM_PC_OK);
    assert(tm_ffa_owner_cancel(s->decoder)==TM_FF_OK);
    return 0;
}
static int consume_cancel(void *self) {
    decoder_state *s=self;
    tm_pc_ticket_v1 taken={0};
    tm_pc_result_v1 result=TM_PC_RESULT_V1_INIT;
    assert(tm_pc_take(s->portal,&taken,&result)==TM_PC_OK);
    assert(result.correlation==TM_TEST_GENERATION && result.provider_generation==TM_TEST_GENERATION);
    assert(result.outcome==TM_PC_CANCELLED && result.completion_observed==1u);
    assert(result.provider_status==TM_FF_ESTATE);
    assert(tm_ffa_owner_accept(s->decoder,taken)==TM_FF_ESTALE);
    assert(tm_pc_settle(s->portal,taken)==TM_PC_OK);
    assert(tm_pc_take(s->portal,&taken,&result)!=TM_PC_OK);
    return 0;
}
static int dispose(void *self) {
    decoder_state *s=self;
    int rc=tm_ffa_destroy(s->decoder);
    if(rc!=TM_FF_OK) return rc;
    s->decoder=NULL;
    assert(tm_pc_seal(s->portal)==TM_PC_OK);
    assert(tm_pc_destroy(s->portal)==TM_PC_OK);
    s->portal=NULL;
    return 0;
}
CMETA_IMPLEMENTS(tm_dso_decoder, decoder_impl, 0u,
    .generation=generation, .prepare=prepare, .run=run, .entered=entered,
    .release_wake=release_wake, .consume=consume, .cancel=cancel,
    .consume_cancel=consume_cancel, .dispose=dispose);
static tm_dso_decoder service={&state,&decoder_impl_vtable};
#define EXPORTS(X) X(interface, (tm_dso_decoder, &service), TM_DSO_EXPORT, TM_DSO_CONTRACT, 1, 0)
CMETA_PLUGIN_DECLARE(decoder_fixture, TM_PLUGIN_ID, (1,0,0), EXPORTS, CMETA_PLUGIN_PASSIVE());
