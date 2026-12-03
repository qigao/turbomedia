#ifndef TURBO_MEDIA_SIP_ATOMIC_H
#define TURBO_MEDIA_SIP_ATOMIC_H

#include <stdint.h>

#ifdef __cplusplus
#include <atomic>

typedef std::atomic<int32_t> sip_atomic_i32_t;
static_assert(sizeof(sip_atomic_i32_t) == sizeof(int32_t), "SIP reference count size");
static_assert(alignof(sip_atomic_i32_t) == alignof(int32_t), "SIP reference count alignment");

static inline int32_t sip_atomic_increment(sip_atomic_i32_t *value) {
  return value->fetch_add(1, std::memory_order_relaxed) + 1;
}

static inline int32_t sip_atomic_decrement(sip_atomic_i32_t *value) {
  return value->fetch_sub(1, std::memory_order_acq_rel) - 1;
}

static inline int32_t sip_atomic_load(const sip_atomic_i32_t *value) {
  return value->load(std::memory_order_acquire);
}
#else
#include <stdatomic.h>

typedef _Atomic int32_t sip_atomic_i32_t;
_Static_assert(sizeof(sip_atomic_i32_t) == sizeof(int32_t), "SIP reference count size");
_Static_assert(_Alignof(sip_atomic_i32_t) == _Alignof(int32_t), "SIP reference count alignment");

static inline int32_t sip_atomic_increment(sip_atomic_i32_t *value) {
  return atomic_fetch_add_explicit(value, 1, memory_order_relaxed) + 1;
}

static inline int32_t sip_atomic_decrement(sip_atomic_i32_t *value) {
  return atomic_fetch_sub_explicit(value, 1, memory_order_acq_rel) - 1;
}

static inline int32_t sip_atomic_load(const sip_atomic_i32_t *value) {
  return atomic_load_explicit(value, memory_order_acquire);
}

#endif
#endif
