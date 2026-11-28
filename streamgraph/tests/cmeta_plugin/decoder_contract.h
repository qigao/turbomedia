#ifndef TM_FFMPEG_CMETA_PROVIDER_TEST_H
#define TM_FFMPEG_CMETA_PROVIDER_TEST_H
#include <cmeta/plugin_decl.h>

#define TM_DSO_EXPORT "streamgraph.decoder"
#define TM_DSO_CONTRACT "turbomedia.test.ffmpeg.decoder.v1"

/* Fully reflected interface methods cross the current CMeta Plugin ABI.
 * The provider's decoder and Portal remain private; only its owner calls
 * prepare, consume and dispose. Worker runs exactly one admitted packet. */
#define TM_DSO_METHODS(X, I) \
    X(I, FR0, int, generation, value, &cmeta_type_int, CMETA_ABI_SCALAR, CMETA_RESULT_VALUE) \
    X(I, FR0, int, prepare, value, &cmeta_type_int, CMETA_ABI_SCALAR, CMETA_RESULT_VALUE) \
    X(I, FR0, int, run, value, &cmeta_type_int, CMETA_ABI_SCALAR, CMETA_RESULT_VALUE) \
    X(I, FR0, int, entered, value, &cmeta_type_int, CMETA_ABI_SCALAR, CMETA_RESULT_VALUE) \
    X(I, FR0, int, release_wake, value, &cmeta_type_int, CMETA_ABI_SCALAR, CMETA_RESULT_VALUE) \
    X(I, FR0, int, consume, value, &cmeta_type_int, CMETA_ABI_SCALAR, CMETA_RESULT_VALUE) \
    X(I, FR0, int, cancel, value, &cmeta_type_int, CMETA_ABI_SCALAR, CMETA_RESULT_VALUE) \
    X(I, FR0, int, consume_cancel, value, &cmeta_type_int, CMETA_ABI_SCALAR, CMETA_RESULT_VALUE) \
    X(I, FR0, int, dispose, value, &cmeta_type_int, CMETA_ABI_SCALAR, CMETA_RESULT_VALUE)
CMETA_INTERFACE(tm_dso_decoder, TM_DSO_METHODS);
#endif
