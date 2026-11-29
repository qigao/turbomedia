#include "provider_contract.h"
#include <cmeta/service_host.h>
#include <turbo_streamgraph_provider_completion.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>

#if defined(_WIN32)
#include <windows.h>
typedef HANDLE worker_thread;
typedef DWORD worker_result;
#define WORKER_CALL WINAPI
#define WORKER_DONE 0
static void yield(void) { Sleep(0); }
#else
#include <pthread.h>
#include <sched.h>
typedef pthread_t worker_thread;
typedef void *worker_result;
#define WORKER_CALL
#define WORKER_DONE NULL
static void yield(void) { sched_yield(); }
#endif

typedef struct generation {
    salts_service_host_generation value;
    salts_configurator_deployment deployments[1];
    salts_configurator_instance instances[1];
    salts_configurator_dependency dependencies[1];
    size_t activation[1];
    salts_service_host_module modules[1];
    cmeta_plugin_ref ref;
    salts_service_host_scope scope;
    tm_test_provider service;
    tm_pc_portal *portal;
    tm_pc_ticket_v1 ticket;
    worker_thread worker;
    int result;
} generation;

static void build(cmeta_plugin_registry *registry,generation *g,const char *path,uint64_t id) {
    const salts_service_host_generation_storage storage={
        g->deployments,1u,g->instances,1u,g->dependencies,1u,g->activation,1u,g->modules,1u
    };
    tm_pc_config_v1 pc=TM_PC_CONFIG_V1_INIT;
    assert(cmeta_plugin_registry_load(registry,path,&g->ref)==CMETA_PLUGIN_OK);
    assert(cmeta_plugin_registry_start(registry,g->ref)==CMETA_PLUGIN_OK);
    const salts_service_host_source source={g->ref,TM_TEST_PROVIDER_EXPORT_ID,NULL,NULL};
    assert(salts_service_host_generation_build(&g->value,id,registry,&storage,
             NULL,0u,&source,1u,NULL,0u)==SALTS_SERVICE_HOST_OK);
    pc.capacity=1u; pc.provider_generation=id;
    assert(tm_pc_create(&pc,&g->portal)==TM_PC_OK);
    assert(tm_pc_begin(g->portal,id,&g->ticket)==TM_PC_OK);
}
static worker_result WORKER_CALL work(void *context) {
    generation *g=context;
    g->result=tm_test_provider_get(&g->service);
    assert(tm_pc_complete(g->portal,g->ticket,g->result)==TM_PC_OK);
    return WORKER_DONE;
}
static void admit(salts_service_host_runtime *runtime,generation *g,uint64_t id) {
    salts_configurator_service service;
    assert(salts_service_host_scope_acquire(runtime,&g->scope)==SALTS_SERVICE_HOST_OK);
    assert(salts_service_host_scope_generation_id(&g->scope)==id);
    assert(salts_service_host_scope_find_service(&g->scope,tm_test_provider_interface(),&service)==SALTS_SERVICE_HOST_OK);
    assert(tm_test_provider_borrow_from_object(service.object,service.interfaces,&g->service)==CMETA_OK);
#if defined(_WIN32)
    g->worker=CreateThread(NULL,0,work,g,0,NULL);
    assert(g->worker!=NULL);
#else
    assert(pthread_create(&g->worker,NULL,work,g)==0);
#endif
    for(unsigned i=0;!tm_test_provider_entered(&g->service);++i) {
        assert(i<100000000u);
        yield();
    }
}
static void finish(salts_service_host_runtime *runtime,cmeta_plugin_registry *registry,
                   generation *g,uint64_t id,bool cancelled) {
    tm_pc_ticket_v1 ticket={0};
    tm_pc_result_v1 result=TM_PC_RESULT_V1_INIT;
    bool quiet=false;
    assert(salts_service_host_generation_drain(runtime,&g->value)==SALTS_SERVICE_HOST_BUSY);
    assert(cmeta_plugin_registry_unload(registry,g->ref)==CMETA_PLUGIN_BUSY);
    assert(tm_test_provider_release(&g->service)==0);
#if defined(_WIN32)
    assert(WaitForSingleObject(g->worker,30000u)==WAIT_OBJECT_0);
    assert(CloseHandle(g->worker)!=0);
#else
    assert(pthread_join(g->worker,NULL)==0);
#endif
    assert(g->result==(int)id);
    assert(tm_pc_take(g->portal,&ticket,&result)==TM_PC_OK);
    assert(result.correlation==id && result.provider_generation==id);
    assert(result.completion_observed==1u && result.provider_status==(int)id);
    assert(result.outcome==(cancelled?TM_PC_CANCELLED:TM_PC_COMPLETED));
    assert(tm_pc_settle(g->portal,ticket)==TM_PC_OK);
    assert(tm_pc_take(g->portal,&ticket,&result)!=TM_PC_OK);
    assert(tm_pc_seal(g->portal)==TM_PC_OK);
    assert(tm_pc_destroy(g->portal)==TM_PC_OK);
    /* Even terminal settlement cannot replace the actual ACE Scope release. */
    assert(salts_service_host_generation_drain(runtime,&g->value)==SALTS_SERVICE_HOST_BUSY);
    assert(cmeta_plugin_registry_unload(registry,g->ref)==CMETA_PLUGIN_BUSY);
    g->service=(tm_test_provider){0};
    assert(salts_service_host_scope_release(&g->scope)==SALTS_SERVICE_HOST_OK);
    assert(salts_service_host_generation_drain(runtime,&g->value)==SALTS_SERVICE_HOST_OK);
    if(!cancelled) assert(cmeta_plugin_registry_request_stop(registry,g->ref)==CMETA_PLUGIN_OK);
    assert(cmeta_plugin_registry_poll_quiescent(registry,g->ref,&quiet)==CMETA_PLUGIN_OK && quiet);
    assert(cmeta_plugin_registry_unload(registry,g->ref)==CMETA_PLUGIN_OK);
}
int main(int argc,char **argv) {
    cmeta_plugin_registry registry={0};
    const cmeta_plugin_registry_config config={2};
    salts_service_host_runtime runtime=SALTS_SERVICE_HOST_RUNTIME_INIT;
    salts_service_host_generation *prior=NULL;
    generation n={0},n1={0};
    assert(argc==3);
    assert(cmeta_plugin_registry_init(&registry,&config)==CMETA_PLUGIN_OK);
    assert(salts_service_host_runtime_init(&runtime)==SALTS_SERVICE_HOST_OK);
    build(&registry,&n,argv[1],101);
    build(&registry,&n1,argv[2],102);
    assert(salts_service_host_runtime_publish(&runtime,&n.value,&prior)==SALTS_SERVICE_HOST_OK && prior==NULL);
    admit(&runtime,&n,101);
    salts_service_host_scope copied=n.scope;
    assert(salts_service_host_scope_generation_id(&copied)==0u);
    assert(salts_service_host_scope_release(&copied)==SALTS_SERVICE_HOST_INVALID_STATE);
    assert(salts_service_host_runtime_publish(&runtime,&n1.value,&prior)==SALTS_SERVICE_HOST_OK && prior==&n.value);
    assert(salts_service_host_generation_drain(&runtime,&n.value)==SALTS_SERVICE_HOST_BUSY);
    assert(cmeta_plugin_registry_request_stop(&registry,n.ref)==CMETA_PLUGIN_OK);
    assert(tm_pc_request_cancel(n.portal,n.ticket)==TM_PC_OK);
    admit(&runtime,&n1,102);
    assert(salts_service_host_runtime_close(&runtime,&prior)==SALTS_SERVICE_HOST_OK && prior==&n1.value);
    finish(&runtime,&registry,&n1,102,false);
    assert(cmeta_plugin_registry_count(&registry)==1u);
    finish(&runtime,&registry,&n,101,true);
    assert(salts_service_host_runtime_destroy(&runtime)==SALTS_SERVICE_HOST_OK);
    assert(cmeta_plugin_registry_destroy(&registry)==CMETA_PLUGIN_OK);
    puts("Native ACE generation replacement, copied Scope rejection, cancelled Portal and real DSO drain passed");
    return 0;
}
