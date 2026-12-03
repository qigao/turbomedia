#ifndef TURBO_MEDIA_BIND_FIELDS_H
#define TURBO_MEDIA_BIND_FIELDS_H

#include <data_bind.h>

/* Media configuration and IVR fields historically use NULL or zero for missing
 * values and accept numeric booleans. Keep those semantics at the reader. */
static inline const char *tm_bind_string(const DataBindValue *value) {
    const char *text;
    return data_bind_value_get_string(value, &text, NULL) == DATA_BIND_OK ? text : NULL;
}

static inline int32_t tm_bind_int32(const DataBindValue *value) {
    int32_t number;
    double real;
    if (data_bind_value_get_int32(value, &number) == DATA_BIND_OK) return number;
    if (data_bind_value_kind(value) == DATA_BIND_VALUE_DOUBLE &&
        data_bind_value_get_double(value, &real) == DATA_BIND_OK &&
        real >= INT32_MIN && real <= INT32_MAX) return (int32_t)real;
    return 0;
}

static inline int64_t tm_bind_int64(const DataBindValue *value) {
    int64_t number;
    double real;
    if (data_bind_value_get_int64(value, &number) == DATA_BIND_OK) return number;
    if (data_bind_value_kind(value) == DATA_BIND_VALUE_DOUBLE &&
        data_bind_value_get_double(value, &real) == DATA_BIND_OK &&
        real >= -0x1p63 && real < 0x1p63) return (int64_t)real;
    return 0;
}

static inline uint64_t tm_bind_uint64(const DataBindValue *value) {
    uint64_t number;
    int boolean;
    if (data_bind_value_get_uint64(value, &number) == DATA_BIND_OK) return number;
    return data_bind_value_get_bool(value, &boolean) == DATA_BIND_OK && boolean;
}

static inline int tm_bind_bool(const DataBindValue *value) {
    double number;
    return data_bind_value_get_double(value, &number) == DATA_BIND_OK && number != 0.0;
}

#endif
