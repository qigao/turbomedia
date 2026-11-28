#include "decoder_contract.h"
#include <turbo_streamgraph_ffmpeg_async.h>
#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdio.h>

typedef struct generation {
    cmeta_plugin_ref ref;
    cmeta_plugin_lease lease;
    tm_dso_decoder service;
    pthread_t worker;
    int result;
} generation;

static void *decode(void *context) {
    generation *g=context;
    g->result=tm_dso_decoder_run(&g->service);
    return NULL;
}
static void load(cmeta_plugin_registry *registry,generation *g,const char *path,int id) {
    const cmeta_plugin_manifest *manifest=NULL;
    const cmeta_plugin_export *entry=NULL;
    assert(cmeta_plugin_registry_load(registry,path,&g->ref)==CMETA_PLUGIN_OK);
    assert(cmeta_plugin_registry_start(registry,g->ref)==CMETA_PLUGIN_OK);
    assert(cmeta_plugin_registry_acquire(registry,g->ref,&g->lease,&manifest)==CMETA_PLUGIN_OK);
    assert(cmeta_plugin_manifest_find_export(manifest,TM_DSO_EXPORT,&entry)==CMETA_PLUGIN_OK);
    assert(cmeta_plugin_export_require_interface(entry,TM_DSO_CONTRACT,1,0,tm_dso_decoder_interface())==CMETA_PLUGIN_OK);
    g->service=*(tm_dso_decoder *)entry->value.interface.value;
    assert(tm_dso_decoder_generation(&g->service)==id);
    assert(tm_dso_decoder_prepare(&g->service)==0);
}
static void start_and_wait(generation *g) {
    assert(pthread_create(&g->worker,NULL,decode,g)==0);
    for(unsigned i=0;!tm_dso_decoder_entered(&g->service);++i) {
        assert(i<100000000u);
        sched_yield();
    }
}
static void retire(cmeta_plugin_registry *registry,generation *g) {
    bool quiet=false;
    cmeta_plugin_lease rejected={0};
    const cmeta_plugin_manifest *manifest=NULL;
    assert(cmeta_plugin_registry_request_stop(registry,g->ref)==CMETA_PLUGIN_OK);
    assert(cmeta_plugin_registry_acquire(registry,g->ref,&rejected,&manifest)==CMETA_PLUGIN_INVALID_STATE);
    assert(!cmeta_plugin_lease_valid(rejected) && manifest==NULL);
    assert(cmeta_plugin_registry_poll_quiescent(registry,g->ref,&quiet)==CMETA_PLUGIN_OK && !quiet);
    assert(cmeta_plugin_registry_unload(registry,g->ref)==CMETA_PLUGIN_BUSY);
}
static void finish(cmeta_plugin_registry *registry,generation *g,int level) {
    bool quiet=false;
    assert(abs(tm_dso_decoder_consume(&g->service)-level)<=7);
    /* Portal completion and pixel delivery do not authorize unloading while
     * the original worker's real wake callback is still on the DSO stack. */
    assert(tm_dso_decoder_dispose(&g->service)==TM_FF_ESTATE);
    assert(cmeta_plugin_registry_unload(registry,g->ref)==CMETA_PLUGIN_BUSY);
    assert(tm_dso_decoder_release_wake(&g->service)==0);
    assert(pthread_join(g->worker,NULL)==0 && g->result==TM_FF_OK);
    assert(tm_dso_decoder_dispose(&g->service)==0);
    g->service=(tm_dso_decoder){0};
    assert(cmeta_plugin_registry_release(registry,&g->lease)==CMETA_PLUGIN_OK);
    assert(cmeta_plugin_registry_poll_quiescent(registry,g->ref,&quiet)==CMETA_PLUGIN_OK && quiet);
    assert(cmeta_plugin_registry_unload(registry,g->ref)==CMETA_PLUGIN_OK);
}
int main(int argc,char **argv) {
    cmeta_plugin_registry registry={0};
    const cmeta_plugin_registry_config config={2};
    generation n={0},n1={0};
    assert(argc==3);
    assert(cmeta_plugin_registry_init(&registry,&config)==CMETA_PLUGIN_OK);
    load(&registry,&n,argv[1],101);
    start_and_wait(&n);
    retire(&registry,&n);
    load(&registry,&n1,argv[2],102);
    start_and_wait(&n1);
    retire(&registry,&n1);
    finish(&registry,&n1,161);
    /* Old generation remains independently mapped and owns its own credit. */
    assert(cmeta_plugin_registry_count(&registry)==1u);
    assert(tm_dso_decoder_generation(&n.service)==101);
    finish(&registry,&n,47);
    assert(cmeta_plugin_registry_count(&registry)==0u);
    assert(cmeta_plugin_registry_destroy(&registry)==CMETA_PLUGIN_OK);
    puts("Real CMeta Plugin lease retains both FFmpeg decoder generations through wake join and Portal settlement");
    return 0;
}
