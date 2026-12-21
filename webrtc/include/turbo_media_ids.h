/**
 * Shared identifier bounds and video layer constants for RTC control/media modules.
 */
#ifndef TURBO_MEDIA_IDS_H
#define TURBO_MEDIA_IDS_H

#ifdef __cplusplus
extern "C" {
#endif

#define TURBO_ROOM_ID_MAX 64
#define TURBO_PARTICIPANT_ID_MAX 64
#define TURBO_TRACK_ID_MAX 64
#define TURBO_USER_ID_MAX 64
#define TURBO_DISPLAY_NAME_MAX 128
#define TURBO_NODE_ID_MAX 64
#define TURBO_CODEC_NAME_MAX 32
#define TURBO_POLICY_SOURCE_MAX 32
#define TURBO_RECORDING_ID_MAX 64
#define TURBO_RECORDING_MODE_MAX 32

typedef enum {
    TURBO_ROOM_TRACK_AUDIO = 1,
    TURBO_ROOM_TRACK_VIDEO = 2
} turbo_room_track_kind_t;

typedef enum {
    TURBO_ROOM_VIDEO_LAYER_NONE = 0,
    TURBO_ROOM_VIDEO_LAYER_LOW = 1,
    TURBO_ROOM_VIDEO_LAYER_MEDIUM = 2,
    TURBO_ROOM_VIDEO_LAYER_HIGH = 3
} turbo_room_video_layer_t;

#ifdef __cplusplus
}
#endif

#endif /* TURBO_MEDIA_IDS_H */
