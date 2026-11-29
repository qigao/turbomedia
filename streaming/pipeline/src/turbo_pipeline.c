#include "turbo_pipeline.h"
#include "pipeline_compositor_internal.h"

#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <data_bind.h>
#include <turbo_rtp_packet.h>
#include <rtp-payload.h>
#include <turbo_media_server.h>
#include <cyaml.h>
#include <threads/threads.h>

#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavformat/avformat.h>
#include <libavutil/avstring.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libavutil/samplefmt.h>
#include <libavutil/time.h>

#define PIPELINE_MAX_NODES 32u
#define PIPELINE_MAX_EDGES 64u
#define PIPELINE_MAX_OPTIONS 16u
#define PIPELINE_MAX_OUTPUTS 8u
#define PIPELINE_ID_SIZE 64u
#define PIPELINE_FACTORY_SIZE 64u
#define PIPELINE_URL_SIZE 1024u
#define PIPELINE_FORMAT_SIZE 64u
#define PIPELINE_CODEC_SIZE 64u
#define PIPELINE_FILTER_SIZE 1024u
#define PIPELINE_OPTION_KEY_SIZE 64u
#define PIPELINE_OPTION_VALUE_SIZE 256u
#define PIPELINE_DEFAULT_OPEN_TIMEOUT_MS 10000
#define PIPELINE_DEFAULT_IO_TIMEOUT_MS 10000
#define PIPELINE_MAX_TIMEOUT_MS 3600000
#define PIPELINE_RUNTIME_DEFAULT_QUEUE_CAPACITY 64u
#define PIPELINE_RUNTIME_MAX_QUEUE_CAPACITY 4096u
#define PIPELINE_RUNTIME_DEFAULT_PACKET_BYTES 2048u
#define PIPELINE_RUNTIME_MAX_PACKET_BYTES 65536u
#define PIPELINE_RUNTIME_DEFAULT_ACCESS_UNIT_BYTES (2u * 1024u * 1024u)
#define PIPELINE_RUNTIME_MAX_ACCESS_UNIT_BYTES (16u * 1024u * 1024u)
#define PIPELINE_RUNTIME_TRACK_COUNT 2u
#define PIPELINE_RUNTIME_INPUT_TRACK_CAPACITY 8u
#define PIPELINE_H264_START_CODE_SIZE 4u

typedef enum pipeline_execution_mode {
    PIPELINE_EXECUTION_FFMPEG = 0,
    PIPELINE_EXECUTION_RUNTIME_RTP
} pipeline_execution_mode_t;

static const char PIPELINE_SCHEMA[] =
    "message PipelineHeader { string api_version; string id; } "
    "message Limits { "
    "  optional int32 open_timeout_ms; "
    "  optional int32 io_timeout_ms; "
    "} "
    "message NodeConfig { "
    "  optional int64 bitrate; "
    "  optional int32 width; "
    "  optional int32 height; "
    "  optional int32 frame_rate; "
    "  optional int32 sample_rate; "
    "  optional int32 channels; "
    "  optional int32 gop_frames; "
    "  optional map<string,string> options; "
    "  optional string url; "
    "  optional string format; "
    "  optional string media; "
    "  optional string codec; "
    "  optional string filters; "
    "} "
    "message Node { "
    "  string id; "
    "  string kind; "
    "  string factory; "
    "} "
    "message Edge { string from; string to; }";

typedef enum pipeline_node_kind {
    PIPELINE_NODE_SOURCE = 0,
    PIPELINE_NODE_DEMUX,
    PIPELINE_NODE_DECODER,
    PIPELINE_NODE_FILTER,
    PIPELINE_NODE_ENCODER,
    PIPELINE_NODE_MUX,
    PIPELINE_NODE_SINK,
    PIPELINE_NODE_INVALID
} pipeline_node_kind_t;

typedef struct pipeline_option {
    char key[PIPELINE_OPTION_KEY_SIZE];
    char value[PIPELINE_OPTION_VALUE_SIZE];
} pipeline_option_t;

typedef struct pipeline_node_config {
    char url[PIPELINE_URL_SIZE];
    char format[PIPELINE_FORMAT_SIZE];
    char media[16];
    char codec[PIPELINE_CODEC_SIZE];
    char filters[PIPELINE_FILTER_SIZE];
    int64_t bitrate;
    int width;
    int height;
    int frame_rate;
    int sample_rate;
    int channels;
    int gop_frames;
    pipeline_option_t options[PIPELINE_MAX_OPTIONS];
    size_t option_count;
} pipeline_node_config_t;

typedef struct pipeline_node {
    char id[PIPELINE_ID_SIZE];
    pipeline_node_kind_t kind;
    char factory[PIPELINE_FACTORY_SIZE];
    pipeline_node_config_t config;
} pipeline_node_t;

typedef struct pipeline_edge {
    char from_id[PIPELINE_ID_SIZE];
    char from_pad[16];
    char to_id[PIPELINE_ID_SIZE];
    char to_pad[16];
} pipeline_edge_t;

typedef struct pipeline_output {
    int mux_node;
    int sink_node;
    AVFormatContext *format;
    AVDictionary *options;
    AVStream *audio_stream;
    AVStream *video_stream;
    int header_written;
} pipeline_output_t;

typedef struct pipeline_runtime_track pipeline_runtime_track_t;

typedef struct pipeline_branch {
    enum AVMediaType media_type;
    int configured;
    int copy;
    int decoder_node;
    int filter_node;
    int encoder_node;
    int input_stream_index;
    AVRational input_time_base;
    AVStream *input_stream;
    AVCodecContext *decoder;
    AVCodecContext *encoder;
    AVFilterGraph *filter_graph;
    AVFilterContext *filter_source;
    AVFilterContext *filter_sink;
    AVRational filter_time_base;
    AVFrame *decoded_frame;
    AVFrame *filtered_frame;
    AVPacket *encoded_packet;
    pipeline_runtime_track_t *runtime_track;
} pipeline_branch_t;

typedef struct pipeline_runtime_queue_entry {
    turbo_media_frame_t frame;
    size_t slot;
} pipeline_runtime_queue_entry_t;

struct pipeline_runtime_track {
    int configured;
    int is_h264;
    int input_track_id;
    int output_track_id;
    turbo_media_track_info_t input_info;
    turbo_media_track_info_t output_info;
    uint8_t *input_extradata;
    void *decoder;
    void *encoder;
    uint32_t input_timestamp;
    int input_timestamp_valid;
    int64_t latest_rtp_pts;
    int rtp_pts_valid;
    uint8_t *packet_buffer;
    size_t packet_capacity;
    uint8_t *access_unit;
    size_t access_unit_size;
    size_t access_unit_capacity;
    pipeline_branch_t *branch;
    turbo_pipeline_error_t *processing_error;
    struct turbo_pipeline *pipeline;
};

typedef struct pipeline_runtime_rtp {
    turbo_media_server_runtime_t *server_runtime;
    turbo_media_protocol_session_t *input_player;
    turbo_media_protocol_session_t *output_publisher;
    turbo_media_source_key_t input_key;
    turbo_media_source_key_t output_key;
    pipeline_runtime_queue_entry_t *entries;
    uint8_t *packet_slots;
    size_t queue_capacity;
    size_t max_packet_bytes;
    size_t head;
    size_t tail;
    size_t count;
    int replay_cached;
    int accepting;
    int sync_initialized;
    atomic_int async_status;
    sync_mutex_t mutex;
    sync_cond_t available;
    pipeline_runtime_track_t tracks[PIPELINE_RUNTIME_TRACK_COUNT];
} pipeline_runtime_rtp_t;

struct turbo_pipeline {
    char id[PIPELINE_ID_SIZE];
    pipeline_node_t nodes[PIPELINE_MAX_NODES];
    size_t node_count;
    pipeline_edge_t edges[PIPELINE_MAX_EDGES];
    size_t edge_count;
    int source_node;
    int demux_node;
    int mux_node;
    int sink_node;
    pipeline_output_t outputs[PIPELINE_MAX_OUTPUTS];
    size_t output_count;
    int open_timeout_ms;
    int io_timeout_ms;
    pipeline_execution_mode_t execution_mode;
    pipeline_branch_t audio;
    pipeline_branch_t video;
    turbo_pipeline_video_frame_editor_fn video_editor;
    void *video_editor_context;
    turbo_pipeline_compositor_t *compositor;
    AVFormatContext *input;
    AVPacket *input_packet;
    AVPacket *output_packet;
    pipeline_runtime_rtp_t runtime_rtp;
    atomic_int state;
    atomic_int stop_requested;
    atomic_llong io_deadline_us;
    atomic_ullong packets_read;
    atomic_ullong packets_written;
    atomic_ullong frames_decoded;
    atomic_ullong frames_encoded;
    atomic_ullong bytes_read;
    atomic_ullong bytes_written;
};

static int pipeline_prepare_runtime_branch(
    turbo_pipeline_t *pipeline, pipeline_branch_t *branch,
    pipeline_runtime_track_t *track, const turbo_media_track_info_t *input_info,
    turbo_media_track_info_t *output_info, turbo_pipeline_error_t *error);
static int pipeline_transcode_packet(turbo_pipeline_t *pipeline,
                                     pipeline_branch_t *branch,
                                     const AVPacket *packet,
                                     turbo_pipeline_error_t *error);

static void pipeline_error_clear(turbo_pipeline_error_t *error) {
    if (error) memset(error, 0, sizeof(*error));
}

static turbo_pipeline_status_t pipeline_error_set(turbo_pipeline_error_t *error,
                                                  turbo_pipeline_status_t code,
                                                  const char *node_id,
                                                  const char *format, ...) {
    va_list args;
    if (error) {
        memset(error, 0, sizeof(*error));
        error->code = code;
        if (node_id) av_strlcpy(error->node_id, node_id, sizeof(error->node_id));
        va_start(args, format);
        vsnprintf(error->message, sizeof(error->message), format, args);
        va_end(args);
    }
    return code;
}

static turbo_pipeline_status_t pipeline_ffmpeg_error(turbo_pipeline_error_t *error,
                                                     const char *node_id,
                                                     const char *operation, int ffmpeg_code) {
    char detail[AV_ERROR_MAX_STRING_SIZE] = {0};
    av_strerror(ffmpeg_code, detail, sizeof(detail));
    return pipeline_error_set(error, TURBO_PIPELINE_EFFMPEG, node_id, "%s: %s (%d)",
                              operation, detail, ffmpeg_code);
}

static int pipeline_copy_string(char *destination, size_t capacity, const char *source,
                                turbo_pipeline_error_t *error, const char *node_id,
                                const char *field) {
    size_t length;
    if (!source) return 1;
    length = strlen(source);
    if (length == 0 || length >= capacity) {
        pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, node_id,
                           "%s length must be in [1, %zu]", field, capacity - 1u);
        return 0;
    }
    memcpy(destination, source, length + 1u);
    return 1;
}

static const DataBindValue *pipeline_field(const DataBindValue *object, const char *name) {
    return object ? data_bind_value_get(object, name) : NULL;
}

static int pipeline_key_allowed(const char *key, const char *const *allowed,
                                size_t allowed_count) {
    size_t i;
    if (!allowed) return 1;
    for (i = 0; i < allowed_count; ++i)
        if (strcmp(key, allowed[i]) == 0) return 1;
    return 0;
}

static cyaml_type_t pipeline_yaml_node_type(const cyaml_node_t *node) {
    return node ? node->type : CYAML_NONE;
}

static cyaml_node_t *pipeline_yaml_mapping_key(const cyaml_node_t *mapping,
                                               size_t index) {
    cyaml_pair_t *pair = cyaml_map_at(mapping, (uint32_t)index);
    return pair ? pair->key : NULL;
}

static int pipeline_validate_mapping_keys(const cyaml_doc_t *document,
                                          const cyaml_node_t *mapping,
                                          const char *path,
                                          const char *const *allowed,
                                          size_t allowed_count,
                                          turbo_pipeline_error_t *error) {
    size_t count;
    size_t i;
    if (!mapping || pipeline_yaml_node_type(mapping) != CYAML_MAP) {
        pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, NULL,
                           "%s must be a YAML mapping", path);
        return 0;
    }
    count = cyaml_map_len(mapping);
    for (i = 0; i < count; ++i) {
        cyaml_node_t *key_node = pipeline_yaml_mapping_key(mapping, i);
        char *key = cyaml_scalar_str(document, key_node);
        size_t j;
        if (!key) {
            pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, NULL,
                               "%s contains a non-string key", path);
            return 0;
        }
        if (!pipeline_key_allowed(key, allowed, allowed_count)) {
            pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, NULL,
                               "%s contains unknown field '%s'", path, key);
            free(key);
            return 0;
        }
        for (j = i + 1; j < count; ++j) {
            char *other = cyaml_scalar_str(
                document, pipeline_yaml_mapping_key(mapping, j));
            int duplicate = other && strcmp(key, other) == 0;
            free(other);
            if (duplicate) {
                pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, NULL,
                                   "%s contains duplicate field '%s'", path, key);
                free(key);
                return 0;
            }
        }
        free(key);
    }
    return 1;
}

static int pipeline_validate_yaml_shape(const char *yaml, size_t yaml_size,
                                        turbo_pipeline_error_t *error) {
    static const char *const root_keys[] = {"api_version", "id", "limits", "nodes",
                                            "edges"};
    static const char *const limit_keys[] = {"open_timeout_ms", "io_timeout_ms"};
    static const char *const node_keys[] = {"id", "kind", "factory", "config"};
    static const char *const config_keys[] = {
        "url",         "format",      "media",       "codec",      "filters",
        "bitrate",     "width",       "height",      "frame_rate", "sample_rate",
        "channels",    "gop_frames",  "options"};
    static const char *const edge_keys[] = {"from", "to"};
    cyaml_doc_t *document = NULL;
    cyaml_node_t *root;
    cyaml_node_t *limits;
    cyaml_node_t *nodes;
    cyaml_node_t *edges;
    cyaml_error_t yaml_error = {0};
    size_t i;
    document = cyaml_parse(yaml, yaml_size, NULL, &yaml_error);
    if (!document) {
        pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, NULL,
                           "YAML syntax validation failed: %s",
                           yaml_error.msg[0] ? yaml_error.msg : "parse failed");
        return 0;
    }
    root = cyaml_root(document);
    if (!pipeline_validate_mapping_keys(document, root, "root", root_keys,
                                        sizeof(root_keys) / sizeof(root_keys[0]), error))
        goto fail;
    limits = cyaml_get(document, root, "limits");
    if (limits &&
        !pipeline_validate_mapping_keys(document, limits, "limits", limit_keys,
                                        sizeof(limit_keys) / sizeof(limit_keys[0]), error))
        goto fail;
    nodes = cyaml_get(document, root, "nodes");
    if (!nodes || pipeline_yaml_node_type(nodes) != CYAML_SEQ) {
        pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, NULL,
                           "nodes must be a YAML sequence");
        goto fail;
    }
    for (i = 0; i < cyaml_seq_len(nodes); ++i) {
        cyaml_node_t *node = cyaml_seq_get(nodes, i);
        cyaml_node_t *config;
        cyaml_node_t *options;
        char path[64];
        snprintf(path, sizeof(path), "nodes[%zu]", i);
        if (!pipeline_validate_mapping_keys(document, node, path, node_keys,
                                            sizeof(node_keys) / sizeof(node_keys[0]),
                                            error))
            goto fail;
        config = cyaml_get(document, node, "config");
        if (!config) continue;
        snprintf(path, sizeof(path), "nodes[%zu].config", i);
        if (!pipeline_validate_mapping_keys(
                document, config, path, config_keys,
                sizeof(config_keys) / sizeof(config_keys[0]), error))
            goto fail;
        options = cyaml_get(document, config, "options");
        if (options) {
            snprintf(path, sizeof(path), "nodes[%zu].config.options", i);
            if (!pipeline_validate_mapping_keys(document, options, path, NULL, 0, error))
                goto fail;
        }
    }
    edges = cyaml_get(document, root, "edges");
    if (!edges || pipeline_yaml_node_type(edges) != CYAML_SEQ) {
        pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, NULL,
                           "edges must be a YAML sequence");
        goto fail;
    }
    for (i = 0; i < cyaml_seq_len(edges); ++i) {
        char path[64];
        snprintf(path, sizeof(path), "edges[%zu]", i);
        if (!pipeline_validate_mapping_keys(
                document, cyaml_seq_get(edges, i), path, edge_keys,
                sizeof(edge_keys) / sizeof(edge_keys[0]), error))
            goto fail;
    }
    cyaml_free(document);
    return 1;

fail:
    cyaml_free(document);
    return 0;
}

static int pipeline_copy_optional_string(const DataBindValue *object, const char *name,
                                         char *destination, size_t capacity,
                                         turbo_pipeline_error_t *error, const char *node_id) {
    const DataBindValue *value = pipeline_field(object, name);
    if (!value) return 1;
    return pipeline_copy_string(destination, capacity, data_bind_value_as_string(value), error,
                                node_id, name);
}

static int pipeline_copy_options(const DataBindValue *config, pipeline_node_t *node,
                                 turbo_pipeline_error_t *error) {
    const DataBindValue *options = pipeline_field(config, "options");
    size_t i;
    if (!options) return 1;
    node->config.option_count = data_bind_value_count(options);
    if (node->config.option_count > PIPELINE_MAX_OPTIONS) {
        pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, node->id,
                           "options exceeds the limit of %u", PIPELINE_MAX_OPTIONS);
        return 0;
    }
    for (i = 0; i < node->config.option_count; ++i) {
        DataBindMapEntry entry = data_bind_value_map_entry_at(options, i);
        if (!pipeline_copy_string(node->config.options[i].key,
                                  sizeof(node->config.options[i].key), entry.key, error,
                                  node->id, "option key") ||
            !pipeline_copy_string(node->config.options[i].value,
                                  sizeof(node->config.options[i].value),
                                  data_bind_value_as_string(entry.value), error, node->id,
                                  "option value"))
            return 0;
    }
    return 1;
}

static pipeline_node_kind_t pipeline_parse_kind(const char *kind) {
    if (!kind) return PIPELINE_NODE_INVALID;
    if (strcmp(kind, "source") == 0) return PIPELINE_NODE_SOURCE;
    if (strcmp(kind, "demux") == 0) return PIPELINE_NODE_DEMUX;
    if (strcmp(kind, "decoder") == 0) return PIPELINE_NODE_DECODER;
    if (strcmp(kind, "filter") == 0) return PIPELINE_NODE_FILTER;
    if (strcmp(kind, "encoder") == 0) return PIPELINE_NODE_ENCODER;
    if (strcmp(kind, "mux") == 0) return PIPELINE_NODE_MUX;
    if (strcmp(kind, "sink") == 0) return PIPELINE_NODE_SINK;
    return PIPELINE_NODE_INVALID;
}

static int pipeline_factory_valid(pipeline_node_kind_t kind, const char *factory) {
    static const char *ffmpeg_factories[] = {
        "ffmpeg.input", "ffmpeg.demux", "ffmpeg.decode", "ffmpeg.filter",
        "ffmpeg.encode", "ffmpeg.mux", "ffmpeg.output"};
    if (!factory || kind >= PIPELINE_NODE_INVALID) return 0;
    if (strcmp(factory, ffmpeg_factories[kind]) == 0) return 1;
    return (kind == PIPELINE_NODE_SOURCE &&
            strcmp(factory, "media.runtime_source") == 0) ||
           (kind == PIPELINE_NODE_DEMUX &&
            strcmp(factory, "rtp.depacketize") == 0) ||
           (kind == PIPELINE_NODE_MUX &&
            strcmp(factory, "rtp.packetize") == 0) ||
           (kind == PIPELINE_NODE_SINK &&
            strcmp(factory, "media.runtime_sink") == 0);
}

static int pipeline_read_node_config(const DataBindValue *config, pipeline_node_t *node,
                                     turbo_pipeline_error_t *error) {
    const DataBindValue *field;
    if (!config) return 1;
    if (!pipeline_copy_optional_string(config, "url", node->config.url,
                                       sizeof(node->config.url), error, node->id) ||
        !pipeline_copy_optional_string(config, "format", node->config.format,
                                       sizeof(node->config.format), error, node->id) ||
        !pipeline_copy_optional_string(config, "media", node->config.media,
                                       sizeof(node->config.media), error, node->id) ||
        !pipeline_copy_optional_string(config, "codec", node->config.codec,
                                       sizeof(node->config.codec), error, node->id) ||
        !pipeline_copy_optional_string(config, "filters", node->config.filters,
                                       sizeof(node->config.filters), error, node->id) ||
        !pipeline_copy_options(config, node, error))
        return 0;

#define PIPELINE_READ_INT(name, member)                                                    \
    do {                                                                                   \
        field = pipeline_field(config, name);                                               \
        if (field) node->config.member = data_bind_value_as_int(field);                     \
    } while (0)
    field = pipeline_field(config, "bitrate");
    if (field) node->config.bitrate = data_bind_value_as_int64(field);
    PIPELINE_READ_INT("width", width);
    PIPELINE_READ_INT("height", height);
    PIPELINE_READ_INT("frame_rate", frame_rate);
    PIPELINE_READ_INT("sample_rate", sample_rate);
    PIPELINE_READ_INT("channels", channels);
    PIPELINE_READ_INT("gop_frames", gop_frames);
#undef PIPELINE_READ_INT
    return 1;
}

static int pipeline_parse_endpoint(const char *text, char *id, size_t id_capacity, char *pad,
                                   size_t pad_capacity, turbo_pipeline_error_t *error) {
    const char *separator = text ? strrchr(text, '.') : NULL;
    size_t id_length;
    size_t pad_length;
    if (!separator || separator == text || separator[1] == '\0') {
        pipeline_error_set(error, TURBO_PIPELINE_EGRAPH, NULL,
                           "endpoint '%s' must use node_id.pad syntax", text ? text : "");
        return 0;
    }
    id_length = (size_t)(separator - text);
    pad_length = strlen(separator + 1);
    if (id_length >= id_capacity || pad_length >= pad_capacity) {
        pipeline_error_set(error, TURBO_PIPELINE_EGRAPH, NULL,
                           "endpoint '%s' exceeds the configured identifier limit", text);
        return 0;
    }
    memcpy(id, text, id_length);
    id[id_length] = '\0';
    memcpy(pad, separator + 1, pad_length + 1u);
    return 1;
}

static int pipeline_find_node(const turbo_pipeline_t *pipeline, const char *id) {
    size_t i;
    for (i = 0; i < pipeline->node_count; ++i)
        if (strcmp(pipeline->nodes[i].id, id) == 0) return (int)i;
    return -1;
}

static int pipeline_find_unique_edge(const turbo_pipeline_t *pipeline, const char *from_id,
                                     const char *from_pad, int *edge_index,
                                     turbo_pipeline_error_t *error) {
    size_t i;
    int found = -1;
    for (i = 0; i < pipeline->edge_count; ++i) {
        if (strcmp(pipeline->edges[i].from_id, from_id) == 0 &&
            strcmp(pipeline->edges[i].from_pad, from_pad) == 0) {
            if (found >= 0) {
                pipeline_error_set(error, TURBO_PIPELINE_EGRAPH, from_id,
                                   "output pad '%s' has more than one edge", from_pad);
                return -1;
            }
            found = (int)i;
        }
    }
    *edge_index = found;
    return 0;
}

static int pipeline_media_matches(const pipeline_node_t *node, const char *media) {
    return strcmp(node->config.media, media) == 0;
}

static int pipeline_collect_outputs(turbo_pipeline_t *pipeline,
                                    turbo_pipeline_error_t *error) {
    unsigned char claimed_sinks[PIPELINE_MAX_NODES] = {0};
    size_t i;
    pipeline->output_count = 0;
    for (i = 0; i < pipeline->node_count; ++i) {
        pipeline_output_t *output;
        int edge_index;
        int sink_node;
        if (pipeline->nodes[i].kind != PIPELINE_NODE_MUX) continue;
        if (pipeline->output_count == PIPELINE_MAX_OUTPUTS) {
            pipeline_error_set(error, TURBO_PIPELINE_EGRAPH,
                               pipeline->nodes[i].id,
                               "FFmpeg output count exceeds the limit of %u",
                               PIPELINE_MAX_OUTPUTS);
            return 0;
        }
        output = &pipeline->outputs[pipeline->output_count];
        output->mux_node = (int)i;
        output->sink_node = -1;
        if (pipeline_find_unique_edge(pipeline, pipeline->nodes[i].id, "out",
                                      &edge_index, error) != 0 ||
            edge_index < 0) {
            if (!error || error->code == TURBO_PIPELINE_OK)
                pipeline_error_set(error, TURBO_PIPELINE_EGRAPH,
                                   pipeline->nodes[i].id,
                                   "mux.out must have exactly one edge");
            return 0;
        }
        sink_node = pipeline_find_node(pipeline, pipeline->edges[edge_index].to_id);
        if (sink_node < 0 ||
            pipeline->nodes[sink_node].kind != PIPELINE_NODE_SINK ||
            strcmp(pipeline->edges[edge_index].to_pad, "in") != 0) {
            pipeline_error_set(error, TURBO_PIPELINE_EGRAPH,
                               pipeline->nodes[i].id,
                               "mux.out must connect to one sink.in");
            return 0;
        }
        if (claimed_sinks[sink_node]) {
            pipeline_error_set(error, TURBO_PIPELINE_EGRAPH,
                               pipeline->nodes[sink_node].id,
                               "sink.in cannot be shared by multiple mux nodes");
            return 0;
        }
        claimed_sinks[sink_node] = 1;
        output->sink_node = sink_node;
        ++pipeline->output_count;
    }
    if (pipeline->output_count == 0) {
        pipeline_error_set(error, TURBO_PIPELINE_EGRAPH, NULL,
                           "graph requires at least one mux and sink output");
        return 0;
    }
    for (i = 0; i < pipeline->node_count; ++i) {
        if (pipeline->nodes[i].kind == PIPELINE_NODE_SINK && !claimed_sinks[i]) {
            pipeline_error_set(error, TURBO_PIPELINE_EGRAPH,
                               pipeline->nodes[i].id,
                               "sink.in must be driven by exactly one mux.out");
            return 0;
        }
    }
    pipeline->mux_node = pipeline->outputs[0].mux_node;
    pipeline->sink_node = pipeline->outputs[0].sink_node;
    return 1;
}

static int pipeline_trace_output_fanout(turbo_pipeline_t *pipeline,
                                        const char *from_id,
                                        const char *from_pad,
                                        const char *media,
                                        unsigned char *used_edges,
                                        turbo_pipeline_error_t *error) {
    unsigned char reached_outputs[PIPELINE_MAX_OUTPUTS] = {0};
    size_t i;
    for (i = 0; i < pipeline->edge_count; ++i) {
        const pipeline_edge_t *edge = &pipeline->edges[i];
        size_t output_index;
        int target_node;
        if (strcmp(edge->from_id, from_id) != 0 ||
            strcmp(edge->from_pad, from_pad) != 0)
            continue;
        target_node = pipeline_find_node(pipeline, edge->to_id);
        for (output_index = 0; output_index < pipeline->output_count;
             ++output_index) {
            if (pipeline->outputs[output_index].mux_node == target_node) break;
        }
        if (output_index == pipeline->output_count ||
            strcmp(edge->to_pad, media) != 0) {
            pipeline_error_set(error, TURBO_PIPELINE_EGRAPH, from_id,
                               "%s.%s must fan out only to mux.%s pads",
                               from_id, from_pad, media);
            return 0;
        }
        if (reached_outputs[output_index]) {
            pipeline_error_set(error, TURBO_PIPELINE_EGRAPH, from_id,
                               "%s.%s has duplicate edges to mux '%s'",
                               from_id, from_pad,
                               pipeline->nodes[target_node].id);
            return 0;
        }
        reached_outputs[output_index] = 1;
        used_edges[i] = 1;
    }
    for (i = 0; i < pipeline->output_count; ++i) {
        if (!reached_outputs[i]) {
            pipeline_error_set(error, TURBO_PIPELINE_EGRAPH, from_id,
                               "%s.%s must connect to every mux.%s pad; missing '%s'",
                               from_id, from_pad, media,
                               pipeline->nodes[pipeline->outputs[i].mux_node].id);
            return 0;
        }
    }
    return 1;
}

static int pipeline_trace_branch(turbo_pipeline_t *pipeline, const char *media,
                                 enum AVMediaType media_type, unsigned char *used_nodes,
                                 unsigned char *used_edges, pipeline_branch_t *branch,
                                 turbo_pipeline_error_t *error) {
    const pipeline_node_t *demux = &pipeline->nodes[pipeline->demux_node];
    int edge_index = -1;
    int node_index;
    const pipeline_edge_t *edge;
    const pipeline_node_t *node;
    size_t i;
    size_t start_edge_count = 0;

    branch->media_type = media_type;
    branch->decoder_node = -1;
    branch->filter_node = -1;
    branch->encoder_node = -1;
    branch->input_stream_index = -1;

    for (i = 0; i < pipeline->edge_count; ++i) {
        if (strcmp(pipeline->edges[i].from_id, demux->id) == 0 &&
            strcmp(pipeline->edges[i].from_pad, media) == 0) {
            if (edge_index < 0) edge_index = (int)i;
            ++start_edge_count;
        }
    }
    if (start_edge_count == 0) return 1;

    branch->configured = 1;
    edge = &pipeline->edges[edge_index];
    node_index = pipeline_find_node(pipeline, edge->to_id);
    node = &pipeline->nodes[node_index];

    if (node->kind == PIPELINE_NODE_MUX) {
        branch->copy = 1;
        return pipeline_trace_output_fanout(pipeline, demux->id, media, media,
                                            used_edges, error);
    }

    if (start_edge_count != 1 || node->kind != PIPELINE_NODE_DECODER ||
        strcmp(edge->to_pad, "in") != 0 ||
        !pipeline_media_matches(node, media)) {
        pipeline_error_set(error, TURBO_PIPELINE_EGRAPH, node->id,
                           "%s branch must use one matching decoder.in or fan out to every mux.%s",
                           media, media);
        return 0;
    }
    used_edges[edge_index] = 1;
    branch->decoder_node = node_index;
    used_nodes[node_index] = 1;

    if (pipeline_find_unique_edge(pipeline, node->id, "out", &edge_index, error) != 0 ||
        edge_index < 0) {
        if (!error || error->code == TURBO_PIPELINE_OK)
            pipeline_error_set(error, TURBO_PIPELINE_EGRAPH, node->id,
                               "decoder.out must have exactly one edge");
        return 0;
    }
    used_edges[edge_index] = 1;
    edge = &pipeline->edges[edge_index];
    node_index = pipeline_find_node(pipeline, edge->to_id);
    node = &pipeline->nodes[node_index];

    if (node->kind == PIPELINE_NODE_FILTER) {
        if (strcmp(edge->to_pad, "in") != 0 || !pipeline_media_matches(node, media)) {
            pipeline_error_set(error, TURBO_PIPELINE_EGRAPH, node->id,
                               "filter must use a matching media and its in pad");
            return 0;
        }
        branch->filter_node = node_index;
        used_nodes[node_index] = 1;
        if (strchr(node->config.filters, ';') || strchr(node->config.filters, '[') ||
            strchr(node->config.filters, ']')) {
            pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, node->id,
                               "v1 filters must be a single-input/single-output chain");
            return 0;
        }
        if (pipeline_find_unique_edge(pipeline, node->id, "out", &edge_index, error) != 0 ||
            edge_index < 0) {
            if (!error || error->code == TURBO_PIPELINE_OK)
                pipeline_error_set(error, TURBO_PIPELINE_EGRAPH, node->id,
                                   "filter.out must have exactly one edge");
            return 0;
        }
        used_edges[edge_index] = 1;
        edge = &pipeline->edges[edge_index];
        node_index = pipeline_find_node(pipeline, edge->to_id);
        node = &pipeline->nodes[node_index];
    }

    if (node->kind != PIPELINE_NODE_ENCODER || strcmp(edge->to_pad, "in") != 0 ||
        !pipeline_media_matches(node, media) || node->config.codec[0] == '\0') {
        pipeline_error_set(error, TURBO_PIPELINE_EGRAPH, node->id,
                           "%s transcode branch requires a matching encoder.in with codec",
                           media);
        return 0;
    }
    branch->encoder_node = node_index;
    used_nodes[node_index] = 1;

    return pipeline_trace_output_fanout(pipeline, node->id, "out", media,
                                        used_edges, error);
}

static int pipeline_validate_dag(const turbo_pipeline_t *pipeline,
                                 turbo_pipeline_error_t *error) {
    unsigned char indegree[PIPELINE_MAX_NODES] = {0};
    unsigned char removed[PIPELINE_MAX_NODES] = {0};
    size_t removed_count = 0;
    size_t i;
    for (i = 0; i < pipeline->edge_count; ++i) {
        int target = pipeline_find_node(pipeline, pipeline->edges[i].to_id);
        if (target < 0) {
            pipeline_error_set(error, TURBO_PIPELINE_EGRAPH, NULL,
                               "edge target node '%s' does not exist",
                               pipeline->edges[i].to_id);
            return 0;
        }
        if (pipeline_find_node(pipeline, pipeline->edges[i].from_id) < 0) {
            pipeline_error_set(error, TURBO_PIPELINE_EGRAPH, NULL,
                               "edge source node '%s' does not exist",
                               pipeline->edges[i].from_id);
            return 0;
        }
        if (indegree[target] == UCHAR_MAX) {
            pipeline_error_set(error, TURBO_PIPELINE_EGRAPH,
                               pipeline->nodes[target].id, "node indegree exceeds limit");
            return 0;
        }
        ++indegree[target];
    }
    while (removed_count < pipeline->node_count) {
        int progressed = 0;
        for (i = 0; i < pipeline->node_count; ++i) {
            size_t j;
            if (removed[i] || indegree[i] != 0) continue;
            removed[i] = 1;
            ++removed_count;
            progressed = 1;
            for (j = 0; j < pipeline->edge_count; ++j) {
                if (strcmp(pipeline->edges[j].from_id, pipeline->nodes[i].id) == 0) {
                    int target = pipeline_find_node(pipeline, pipeline->edges[j].to_id);
                    --indegree[target];
                }
            }
        }
        if (!progressed) {
            pipeline_error_set(error, TURBO_PIPELINE_EGRAPH, NULL,
                               "graph contains a cycle");
            return 0;
        }
    }
    return 1;
}

static int pipeline_validate_backbone(turbo_pipeline_t *pipeline, unsigned char *used_nodes,
                                      unsigned char *used_edges,
                                      turbo_pipeline_error_t *error) {
    int source_edge;
    size_t i;
    const pipeline_node_t *source = &pipeline->nodes[pipeline->source_node];
    if (pipeline_find_unique_edge(pipeline, source->id, "out", &source_edge, error) != 0 ||
        source_edge < 0) {
        if (!error || error->code == TURBO_PIPELINE_OK)
            pipeline_error_set(error, TURBO_PIPELINE_EGRAPH, source->id,
                               "source.out must have exactly one edge");
        return 0;
    }
    if (pipeline_find_node(pipeline, pipeline->edges[source_edge].to_id) !=
            pipeline->demux_node ||
        strcmp(pipeline->edges[source_edge].to_pad, "in") != 0) {
        pipeline_error_set(error, TURBO_PIPELINE_EGRAPH, source->id,
                           "source.out must connect to demux.in");
        return 0;
    }
    used_nodes[pipeline->source_node] = 1;
    used_nodes[pipeline->demux_node] = 1;
    used_edges[source_edge] = 1;
    for (i = 0; i < pipeline->output_count; ++i) {
        const pipeline_output_t *output = &pipeline->outputs[i];
        const pipeline_node_t *mux = &pipeline->nodes[output->mux_node];
        int mux_edge;
        if (pipeline_find_unique_edge(pipeline, mux->id, "out", &mux_edge,
                                      error) != 0 ||
            mux_edge < 0) {
            if (!error || error->code == TURBO_PIPELINE_OK)
                pipeline_error_set(error, TURBO_PIPELINE_EGRAPH, mux->id,
                                   "mux.out must have exactly one edge");
            return 0;
        }
        if (pipeline_find_node(pipeline, pipeline->edges[mux_edge].to_id) !=
                output->sink_node ||
            strcmp(pipeline->edges[mux_edge].to_pad, "in") != 0) {
            pipeline_error_set(error, TURBO_PIPELINE_EGRAPH, mux->id,
                               "mux.out must connect to its sink.in");
            return 0;
        }
        used_nodes[output->mux_node] = 1;
        used_nodes[output->sink_node] = 1;
        used_edges[mux_edge] = 1;
    }
    return 1;
}

static int pipeline_config_has_numbers(const pipeline_node_config_t *config) {
    return config->bitrate != 0 || config->width != 0 || config->height != 0 ||
           config->frame_rate != 0 || config->sample_rate != 0 ||
           config->channels != 0 || config->gop_frames != 0;
}

static int pipeline_validate_node_config(const pipeline_node_t *node,
                                         turbo_pipeline_error_t *error) {
    const pipeline_node_config_t *config = &node->config;
    int media_is_audio = strcmp(config->media, "audio") == 0;
    int media_is_video = strcmp(config->media, "video") == 0;
    if (config->bitrate < 0 || config->width < 0 || config->height < 0 ||
        config->frame_rate < 0 || config->sample_rate < 0 ||
        config->channels < 0 || config->gop_frames < 0) {
        pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, node->id,
                           "numeric configuration values cannot be negative");
        return 0;
    }
    switch (node->kind) {
        case PIPELINE_NODE_SOURCE:
            if (!config->url[0] || config->format[0] || config->media[0] ||
                config->codec[0] || config->filters[0] ||
                pipeline_config_has_numbers(config)) {
                pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, node->id,
                                   "source accepts only url and options");
                return 0;
            }
            break;
        case PIPELINE_NODE_DEMUX:
            if (config->url[0] || config->media[0] || config->codec[0] ||
                config->filters[0] || pipeline_config_has_numbers(config) ||
                (strcmp(node->factory, "rtp.depacketize") == 0 &&
                 (config->format[0] || config->option_count != 0))) {
                pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, node->id,
                                   strcmp(node->factory, "rtp.depacketize") == 0
                                       ? "RTP depacketizer accepts no config in v1"
                                       : "demux accepts only format and options");
                return 0;
            }
            break;
        case PIPELINE_NODE_DECODER:
            if ((!media_is_audio && !media_is_video) || config->url[0] ||
                config->format[0] || config->codec[0] || config->filters[0] ||
                pipeline_config_has_numbers(config)) {
                pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, node->id,
                                   "decoder accepts media and decoder options");
                return 0;
            }
            break;
        case PIPELINE_NODE_FILTER:
            if ((!media_is_audio && !media_is_video) || !config->filters[0] ||
                config->url[0] || config->format[0] || config->codec[0] ||
                config->option_count != 0 || pipeline_config_has_numbers(config)) {
                pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, node->id,
                                   "filter requires media and filters only");
                return 0;
            }
            break;
        case PIPELINE_NODE_ENCODER:
            if ((!media_is_audio && !media_is_video) || !config->codec[0] ||
                config->url[0] || config->format[0] || config->filters[0] ||
                (media_is_audio &&
                 (config->width || config->height || config->frame_rate ||
                  config->gop_frames)) ||
                (media_is_video && (config->sample_rate || config->channels))) {
                pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, node->id,
                                   "encoder configuration does not match its media type");
                return 0;
            }
            break;
        case PIPELINE_NODE_MUX:
            if (config->url[0] || config->media[0] || config->codec[0] ||
                config->filters[0] || pipeline_config_has_numbers(config) ||
                (strcmp(node->factory, "rtp.packetize") == 0 &&
                 (config->format[0] || config->option_count != 0))) {
                pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, node->id,
                                   strcmp(node->factory, "rtp.packetize") == 0
                                       ? "RTP packetizer accepts no config in v1"
                                       : "mux accepts only format and options");
                return 0;
            }
            break;
        case PIPELINE_NODE_SINK:
            if (!config->url[0] || config->format[0] || config->media[0] ||
                config->codec[0] || config->filters[0] ||
                pipeline_config_has_numbers(config)) {
                pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, node->id,
                                   "sink accepts only url and options");
                return 0;
            }
            break;
        default:
            return 0;
    }
    return 1;
}

static int pipeline_validate_graph(turbo_pipeline_t *pipeline,
                                   turbo_pipeline_error_t *error) {
    unsigned char used_nodes[PIPELINE_MAX_NODES] = {0};
    unsigned char used_edges[PIPELINE_MAX_EDGES] = {0};
    size_t i;
    int kind_counts[PIPELINE_NODE_INVALID] = {0};

    for (i = 0; i < pipeline->node_count; ++i) {
        pipeline_node_t *node = &pipeline->nodes[i];
        size_t j;
        if (node->kind == PIPELINE_NODE_INVALID ||
            !pipeline_factory_valid(node->kind, node->factory)) {
            pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, node->id,
                               "factory '%s' is not valid for this node kind",
                               node->factory);
            return 0;
        }
        if (!pipeline_validate_node_config(node, error)) return 0;
        ++kind_counts[node->kind];
        for (j = i + 1; j < pipeline->node_count; ++j) {
            if (strcmp(node->id, pipeline->nodes[j].id) == 0) {
                pipeline_error_set(error, TURBO_PIPELINE_EGRAPH, node->id,
                                   "node id is duplicated");
                return 0;
            }
        }
    }
    if (kind_counts[PIPELINE_NODE_SOURCE] != 1 ||
        kind_counts[PIPELINE_NODE_DEMUX] != 1 ||
        kind_counts[PIPELINE_NODE_MUX] < 1 ||
        kind_counts[PIPELINE_NODE_MUX] != kind_counts[PIPELINE_NODE_SINK]) {
        pipeline_error_set(error, TURBO_PIPELINE_EGRAPH, NULL,
                           "v1 requires exactly one source and demux plus matching mux/sink counts");
        return 0;
    }
    for (i = 0; i < pipeline->node_count; ++i) {
        switch (pipeline->nodes[i].kind) {
            case PIPELINE_NODE_SOURCE: pipeline->source_node = (int)i; break;
            case PIPELINE_NODE_DEMUX: pipeline->demux_node = (int)i; break;
            default: break;
        }
    }
    if (!pipeline_collect_outputs(pipeline, error)) return 0;
    if (pipeline->nodes[pipeline->source_node].config.url[0] == '\0') {
        pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, NULL,
                           "source node requires a non-empty URL");
        return 0;
    }
    for (i = 0; i < pipeline->output_count; ++i) {
        if (pipeline->nodes[pipeline->outputs[i].sink_node].config.url[0] == '\0') {
            pipeline_error_set(error, TURBO_PIPELINE_ECONFIG,
                               pipeline->nodes[pipeline->outputs[i].sink_node].id,
                               "sink node requires a non-empty URL");
            return 0;
        }
    }
    if (strcmp(pipeline->nodes[pipeline->source_node].factory, "ffmpeg.input") == 0 &&
        strcmp(pipeline->nodes[pipeline->demux_node].factory, "ffmpeg.demux") == 0) {
        for (i = 0; i < pipeline->output_count; ++i) {
            if (strcmp(pipeline->nodes[pipeline->outputs[i].mux_node].factory,
                       "ffmpeg.mux") != 0 ||
                strcmp(pipeline->nodes[pipeline->outputs[i].sink_node].factory,
                       "ffmpeg.output") != 0)
                break;
        }
        if (i != pipeline->output_count) {
            pipeline_error_set(error, TURBO_PIPELINE_EGRAPH, NULL,
                               "all FFmpeg outputs must use ffmpeg.mux and ffmpeg.output");
            return 0;
        }
        pipeline->execution_mode = PIPELINE_EXECUTION_FFMPEG;
    } else if (
        strcmp(pipeline->nodes[pipeline->source_node].factory,
               "media.runtime_source") == 0 &&
        strcmp(pipeline->nodes[pipeline->demux_node].factory,
               "rtp.depacketize") == 0 &&
        pipeline->output_count == 1 &&
        strcmp(pipeline->nodes[pipeline->mux_node].factory,
               "rtp.packetize") == 0 &&
        strcmp(pipeline->nodes[pipeline->sink_node].factory,
               "media.runtime_sink") == 0) {
        pipeline->execution_mode = PIPELINE_EXECUTION_RUNTIME_RTP;
    } else {
        pipeline_error_set(error, TURBO_PIPELINE_EGRAPH, NULL,
                           "factories must form an FFmpeg output set or one Runtime/RTP path");
        return 0;
    }
    if (!pipeline_validate_dag(pipeline, error) ||
        !pipeline_validate_backbone(pipeline, used_nodes, used_edges, error) ||
        !pipeline_trace_branch(pipeline, "audio", AVMEDIA_TYPE_AUDIO, used_nodes,
                               used_edges, &pipeline->audio, error) ||
        !pipeline_trace_branch(pipeline, "video", AVMEDIA_TYPE_VIDEO, used_nodes,
                               used_edges, &pipeline->video, error))
        return 0;
    if (!pipeline->audio.configured && !pipeline->video.configured) {
        pipeline_error_set(error, TURBO_PIPELINE_EGRAPH, NULL,
                           "graph must contain an audio or video branch");
        return 0;
    }
    for (i = 0; i < pipeline->node_count; ++i) {
        if (!used_nodes[i]) {
            pipeline_error_set(error, TURBO_PIPELINE_EGRAPH, pipeline->nodes[i].id,
                               "node is not part of a supported v1 execution path");
            return 0;
        }
    }
    for (i = 0; i < pipeline->edge_count; ++i) {
        if (!used_edges[i]) {
            pipeline_error_set(error, TURBO_PIPELINE_EGRAPH, pipeline->edges[i].from_id,
                               "edge from %s.%s is not part of a supported v1 path",
                               pipeline->edges[i].from_id, pipeline->edges[i].from_pad);
            return 0;
        }
    }
    return 1;
}

static int pipeline_read_yaml(turbo_pipeline_t *pipeline, const char *yaml, size_t yaml_size,
                              turbo_pipeline_error_t *error) {
    DataBind *codec = NULL;
    DataBindError bind_error = {sizeof(bind_error)};
    DataBindValue *header = NULL;
    DataBindValue *nodes = NULL;
    DataBindValue *edges = NULL;
    DataBindValue *limits = NULL;
    size_t i;
    DataBindStatus status;

    if (data_bind_create_from_text(PIPELINE_SCHEMA, sizeof(PIPELINE_SCHEMA) - 1u, &codec,
                                   &bind_error) != DATA_BIND_OK) {
        pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, NULL,
                           "internal pipeline schema is invalid: %s", bind_error.message);
        return 0;
    }
    bind_error.size = sizeof(bind_error);
    if (data_bind_parse_yaml(codec, "PipelineHeader", yaml, yaml_size, &header,
                             &bind_error) != DATA_BIND_OK) {
        pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, NULL,
                           "YAML validation failed at %d:%d%s%s: %s", bind_error.line,
                           bind_error.column, bind_error.path[0] ? " path " : "",
                           bind_error.path, bind_error.message);
        data_bind_free(codec);
        return 0;
    }
    if (strcmp(data_bind_value_as_string(pipeline_field(header, "api_version")),
               "turbo.media.pipeline/v1") != 0) {
        pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, NULL,
                           "api_version must be turbo.media.pipeline/v1");
        goto fail;
    }
    if (!pipeline_copy_string(pipeline->id, sizeof(pipeline->id),
                              data_bind_value_as_string(pipeline_field(header, "id")), error,
                              NULL, "id"))
        goto fail;

    pipeline->open_timeout_ms = PIPELINE_DEFAULT_OPEN_TIMEOUT_MS;
    pipeline->io_timeout_ms = PIPELINE_DEFAULT_IO_TIMEOUT_MS;
    bind_error.size = sizeof(bind_error);
    status = data_bind_parse_yaml_path(codec, "Limits", yaml, yaml_size, "/limits",
                                       &limits, &bind_error);
    if (status == DATA_BIND_OK) {
        const DataBindValue *value = pipeline_field(limits, "open_timeout_ms");
        if (value) pipeline->open_timeout_ms = data_bind_value_as_int(value);
        value = pipeline_field(limits, "io_timeout_ms");
        if (value) pipeline->io_timeout_ms = data_bind_value_as_int(value);
    } else if (!strstr(bind_error.message, "matched no values")) {
        pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, NULL,
                           "limits validation failed: %s", bind_error.message);
        goto fail;
    }
    if (pipeline->open_timeout_ms <= 0 ||
        pipeline->open_timeout_ms > PIPELINE_MAX_TIMEOUT_MS ||
        pipeline->io_timeout_ms <= 0 || pipeline->io_timeout_ms > PIPELINE_MAX_TIMEOUT_MS) {
        pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, NULL,
                           "timeouts must be in [1, %d] milliseconds",
                           PIPELINE_MAX_TIMEOUT_MS);
        goto fail;
    }

    bind_error.size = sizeof(bind_error);
    if (data_bind_parse_yaml_path_all(codec, "Node", yaml, yaml_size, "/nodes[*]",
                                      &nodes, &bind_error) != DATA_BIND_OK) {
        pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, NULL,
                           "nodes validation failed: %s", bind_error.message);
        goto fail;
    }
    pipeline->node_count = data_bind_value_count(nodes);
    if (pipeline->node_count == 0 || pipeline->node_count > PIPELINE_MAX_NODES) {
        pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, NULL,
                           "nodes count must be in [1, %u]", PIPELINE_MAX_NODES);
        goto fail;
    }
    for (i = 0; i < pipeline->node_count; ++i) {
        const DataBindValue *value = data_bind_value_at(nodes, i);
        pipeline_node_t *node = &pipeline->nodes[i];
        DataBindValue *config = NULL;
        char config_path[64];
        const char *kind;
        if (!pipeline_copy_string(node->id, sizeof(node->id),
                                  data_bind_value_as_string(pipeline_field(value, "id")),
                                  error, NULL, "node id"))
            goto fail;
        kind = data_bind_value_as_string(pipeline_field(value, "kind"));
        node->kind = pipeline_parse_kind(kind);
        if (!pipeline_copy_string(node->factory, sizeof(node->factory),
                                  data_bind_value_as_string(pipeline_field(value, "factory")),
                                  error, node->id, "factory"))
            goto fail;
        snprintf(config_path, sizeof(config_path), "/nodes[%zu]/config", i);
        bind_error.size = sizeof(bind_error);
        status = data_bind_parse_yaml_path(codec, "NodeConfig", yaml, yaml_size,
                                           config_path, &config, &bind_error);
        if (status == DATA_BIND_OK) {
            if (!pipeline_read_node_config(config, node, error)) {
                data_bind_value_free(config);
                goto fail;
            }
            data_bind_value_free(config);
        } else if (!strstr(bind_error.message, "matched no values")) {
            pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, node->id,
                               "node config validation failed: %s",
                               bind_error.message);
            goto fail;
        }
    }

    bind_error.size = sizeof(bind_error);
    if (data_bind_parse_yaml_path_all(codec, "Edge", yaml, yaml_size, "/edges[*]",
                                      &edges, &bind_error) != DATA_BIND_OK) {
        pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, NULL,
                           "edges validation failed: %s", bind_error.message);
        goto fail;
    }
    pipeline->edge_count = data_bind_value_count(edges);
    if (pipeline->edge_count == 0 || pipeline->edge_count > PIPELINE_MAX_EDGES) {
        pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, NULL,
                           "edges count must be in [1, %u]", PIPELINE_MAX_EDGES);
        goto fail;
    }
    for (i = 0; i < pipeline->edge_count; ++i) {
        const DataBindValue *value = data_bind_value_at(edges, i);
        const char *from = data_bind_value_as_string(pipeline_field(value, "from"));
        const char *to = data_bind_value_as_string(pipeline_field(value, "to"));
        if (!pipeline_parse_endpoint(from, pipeline->edges[i].from_id,
                                     sizeof(pipeline->edges[i].from_id),
                                     pipeline->edges[i].from_pad,
                                     sizeof(pipeline->edges[i].from_pad), error) ||
            !pipeline_parse_endpoint(to, pipeline->edges[i].to_id,
                                     sizeof(pipeline->edges[i].to_id),
                                     pipeline->edges[i].to_pad,
                                     sizeof(pipeline->edges[i].to_pad), error))
            goto fail;
    }
    data_bind_value_free(edges);
    data_bind_value_free(nodes);
    data_bind_value_free(limits);
    data_bind_value_free(header);
    data_bind_free(codec);
    return 1;

fail:
    data_bind_value_free(edges);
    data_bind_value_free(nodes);
    data_bind_value_free(limits);
    data_bind_value_free(header);
    data_bind_free(codec);
    return 0;
}

static int pipeline_interrupt(void *opaque) {
    turbo_pipeline_t *pipeline = (turbo_pipeline_t *)opaque;
    long long deadline;
    if (!pipeline) return 0;
    if (atomic_load_explicit(&pipeline->stop_requested, memory_order_relaxed)) return 1;
    deadline = atomic_load_explicit(&pipeline->io_deadline_us, memory_order_relaxed);
    return deadline > 0 && av_gettime_relative() >= deadline;
}

static void pipeline_set_deadline(turbo_pipeline_t *pipeline, int timeout_ms) {
    long long deadline = av_gettime_relative() + (long long)timeout_ms * 1000LL;
    atomic_store_explicit(&pipeline->io_deadline_us, deadline, memory_order_relaxed);
}

static void pipeline_clear_deadline(turbo_pipeline_t *pipeline) {
    atomic_store_explicit(&pipeline->io_deadline_us, 0, memory_order_relaxed);
}

static const char *pipeline_option_value(const pipeline_node_t *node,
                                         const char *key) {
    size_t i;
    const char *value = NULL;
    for (i = 0; i < node->config.option_count; ++i) {
        if (strcmp(node->config.options[i].key, key) == 0) {
            if (value) return NULL;
            value = node->config.options[i].value;
        }
    }
    return value;
}

static int pipeline_runtime_size_option(const pipeline_node_t *node,
                                        const char *key,
                                        size_t default_value,
                                        size_t maximum,
                                        size_t *result,
                                        turbo_pipeline_error_t *error) {
    const char *value = pipeline_option_value(node, key);
    char *end = NULL;
    unsigned long long parsed;
    if (!value) {
        *result = default_value;
        return 1;
    }
    errno = 0;
    parsed = strtoull(value, &end, 10);
    if (errno != 0 || end == value || *end != '\0' || parsed == 0 ||
        parsed > maximum) {
        pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, node->id,
                           "option '%s' must be an integer in [1, %zu]",
                           key, maximum);
        return 0;
    }
    *result = (size_t)parsed;
    return 1;
}

static int pipeline_runtime_bool_option(const pipeline_node_t *node,
                                        const char *key,
                                        int default_value,
                                        int *result,
                                        turbo_pipeline_error_t *error) {
    const char *value = pipeline_option_value(node, key);
    if (!value) {
        *result = default_value;
        return 1;
    }
    if (strcmp(value, "0") == 0 || strcmp(value, "false") == 0) {
        *result = 0;
        return 1;
    }
    if (strcmp(value, "1") == 0 || strcmp(value, "true") == 0) {
        *result = 1;
        return 1;
    }
    pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, node->id,
                       "option '%s' must be true, false, 1 or 0", key);
    return 0;
}

static int pipeline_runtime_options_valid(const pipeline_node_t *node,
                                          const char *const *allowed,
                                          size_t allowed_count,
                                          turbo_pipeline_error_t *error) {
    size_t i;
    size_t j;
    for (i = 0; i < node->config.option_count; ++i) {
        int found = 0;
        for (j = 0; j < allowed_count; ++j) {
            if (strcmp(node->config.options[i].key, allowed[j]) == 0) {
                found = 1;
                break;
            }
        }
        if (!found) {
            pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, node->id,
                               "unsupported Runtime/RTP option '%s'",
                               node->config.options[i].key);
            return 0;
        }
        for (j = i + 1; j < node->config.option_count; ++j) {
            if (strcmp(node->config.options[i].key,
                       node->config.options[j].key) == 0) {
                pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, node->id,
                                   "Runtime/RTP option '%s' is duplicated",
                                   node->config.options[i].key);
                return 0;
            }
        }
    }
    return 1;
}

static int pipeline_runtime_parse_key(const pipeline_node_t *node,
                                      turbo_media_source_key_t *key,
                                      turbo_pipeline_error_t *error) {
    const char *first = strchr(node->config.url, '/');
    const char *second = first ? strchr(first + 1, '/') : NULL;
    char vhost[TURBO_MEDIA_MAX_VHOST_LEN];
    char app[TURBO_MEDIA_MAX_APP_LEN];
    size_t vhost_size;
    size_t app_size;
    if (!first || !second || first == node->config.url || second == first + 1 ||
        second[1] == '\0' || strchr(second + 1, '/')) {
        pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, node->id,
                           "Runtime URL must use vhost/app/stream syntax");
        return 0;
    }
    vhost_size = (size_t)(first - node->config.url);
    app_size = (size_t)(second - first - 1);
    if (vhost_size >= sizeof(vhost) || app_size >= sizeof(app)) {
        pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, node->id,
                           "Runtime URL component exceeds its size limit");
        return 0;
    }
    memcpy(vhost, node->config.url, vhost_size);
    vhost[vhost_size] = '\0';
    memcpy(app, first + 1, app_size);
    app[app_size] = '\0';
    if (turbo_media_source_key_init(key, vhost, app, second + 1) !=
        TURBO_MEDIA_OK) {
        pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, node->id,
                           "Runtime URL contains an invalid source key");
        return 0;
    }
    return 1;
}

static void *pipeline_runtime_packet_alloc(void *parameter, int bytes) {
    pipeline_runtime_track_t *track = (pipeline_runtime_track_t *)parameter;
    if (!track || bytes <= 0 || (size_t)bytes > track->packet_capacity)
        return NULL;
    return track->packet_buffer;
}

static void pipeline_runtime_packet_free(void *parameter, void *packet) {
    (void)parameter;
    (void)packet;
}

static int pipeline_runtime_encoded_packet(void *parameter,
                                           const void *packet,
                                           int bytes,
                                           uint32_t timestamp,
                                           int flags) {
    pipeline_runtime_track_t *track = (pipeline_runtime_track_t *)parameter;
    turbo_pipeline_t *pipeline;
    turbo_media_frame_t frame;
    int rc;
    (void)flags;
    if (!track || !packet || bytes <= 0) return TURBO_MEDIA_ERR_INVALID;
    pipeline = track->pipeline;
    memset(&frame, 0, sizeof(frame));
    frame.track_id = track->output_track_id;
    frame.data = (const uint8_t *)packet;
    frame.size = (size_t)bytes;
    frame.pts = timestamp;
    frame.dts = timestamp;
    rc = turbo_media_server_protocol_session_publish(
        pipeline->runtime_rtp.output_publisher, &frame);
    if (rc != TURBO_MEDIA_OK) return rc;
    atomic_fetch_add_explicit(&pipeline->packets_written, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&pipeline->bytes_written,
                              (unsigned long long)frame.size,
                              memory_order_relaxed);
    return TURBO_MEDIA_OK;
}

static int pipeline_runtime_unwrap_pts(pipeline_runtime_track_t *track,
                                      uint32_t timestamp, int64_t *pts) {
    int64_t delta;
    if (!track->rtp_pts_valid) {
        track->latest_rtp_pts = timestamp;
        track->rtp_pts_valid = 1;
        *pts = timestamp;
        return 1;
    }
    delta = (uint32_t)(timestamp - (uint32_t)track->latest_rtp_pts);
    if (delta == INT64_C(2147483648)) return 0;
    if (delta > INT32_MAX) delta -= INT64_C(4294967296);
    if ((delta > 0 && track->latest_rtp_pts > INT64_MAX - delta) ||
        (delta < 0 && track->latest_rtp_pts <= INT64_MIN - delta))
        return 0;
    *pts = track->latest_rtp_pts + delta;
    if (delta > 0) track->latest_rtp_pts = *pts;
    return 1;
}

static int pipeline_runtime_emit_access_unit(pipeline_runtime_track_t *track,
                                             const uint8_t *data,
                                             size_t size,
                                             uint32_t timestamp) {
    turbo_pipeline_t *pipeline = track->pipeline;
    AVPacket *packet;
    int64_t pts;
    int rc;
    if (size == 0 || size > INT_MAX) return TURBO_MEDIA_ERR_INVALID;
    if (track->branch->copy) {
        atomic_fetch_add_explicit(&pipeline->frames_encoded, 1,
                                  memory_order_relaxed);
        rc = rtp_payload_encode_input(track->encoder, data, (int)size,
                                      timestamp);
        return rc == 0 ? TURBO_MEDIA_OK : TURBO_MEDIA_ERR_STATE;
    }
    if (!pipeline_runtime_unwrap_pts(track, timestamp, &pts)) {
        pipeline_error_set(track->processing_error, TURBO_PIPELINE_EINVAL,
                           pipeline->nodes[pipeline->demux_node].id,
                           "cannot unwrap Runtime/RTP timestamp");
        return TURBO_MEDIA_ERR_INVALID;
    }
    packet = av_packet_alloc();
    if (!packet) {
        pipeline_error_set(track->processing_error, TURBO_PIPELINE_ENOMEM,
                           pipeline->nodes[track->branch->decoder_node].id,
                           "cannot allocate Runtime transcode packet");
        return TURBO_MEDIA_ERR_NOMEM;
    }
    rc = av_new_packet(packet, (int)size);
    if (rc < 0) {
        pipeline_ffmpeg_error(track->processing_error,
                              pipeline->nodes[track->branch->decoder_node].id,
                              "allocate Runtime transcode payload", rc);
        av_packet_free(&packet);
        return TURBO_MEDIA_ERR_NOMEM;
    }
    memcpy(packet->data, data, size);
    packet->pts = pts;
    packet->dts = pts;
    rc = pipeline_transcode_packet(pipeline, track->branch, packet,
                                   track->processing_error);
    av_packet_free(&packet);
    return rc ? TURBO_MEDIA_OK : TURBO_MEDIA_ERR_STATE;
}

static int pipeline_runtime_decoded_payload(void *parameter,
                                            const void *packet,
                                            int bytes,
                                            uint32_t timestamp,
                                            int flags) {
    static const uint8_t start_code[PIPELINE_H264_START_CODE_SIZE] =
        {0x00, 0x00, 0x00, 0x01};
    pipeline_runtime_track_t *track = (pipeline_runtime_track_t *)parameter;
    turbo_pipeline_t *pipeline;
    if (!track || !packet || bytes <= 0 || flags != 0)
        return TURBO_MEDIA_ERR_INVALID;
    pipeline = track->pipeline;
    if (track->branch->copy)
        atomic_fetch_add_explicit(&pipeline->frames_decoded, 1,
                                  memory_order_relaxed);
    if (!track->is_h264)
        return pipeline_runtime_emit_access_unit(
            track, (const uint8_t *)packet, (size_t)bytes, timestamp);
    if (track->input_timestamp_valid && track->input_timestamp != timestamp &&
        track->access_unit_size != 0)
        return TURBO_MEDIA_ERR_STATE;
    track->input_timestamp = timestamp;
    track->input_timestamp_valid = 1;
    if (track->access_unit_capacity < PIPELINE_H264_START_CODE_SIZE ||
        track->access_unit_size >
            track->access_unit_capacity - PIPELINE_H264_START_CODE_SIZE ||
        (size_t)bytes >
            track->access_unit_capacity - track->access_unit_size -
                PIPELINE_H264_START_CODE_SIZE)
        return TURBO_MEDIA_ERR_FULL;
    memcpy(track->access_unit + track->access_unit_size, start_code,
           sizeof(start_code));
    track->access_unit_size += sizeof(start_code);
    memcpy(track->access_unit + track->access_unit_size, packet, (size_t)bytes);
    track->access_unit_size += (size_t)bytes;
    return TURBO_MEDIA_OK;
}

static pipeline_runtime_track_t *pipeline_runtime_find_track(
    pipeline_runtime_rtp_t *runtime, int input_track_id) {
    size_t i;
    for (i = 0; i < PIPELINE_RUNTIME_TRACK_COUNT; ++i) {
        if (runtime->tracks[i].configured &&
            runtime->tracks[i].input_track_id == input_track_id)
            return &runtime->tracks[i];
    }
    return NULL;
}

static int pipeline_runtime_process_packet(turbo_pipeline_t *pipeline,
                                           const turbo_media_frame_t *frame,
                                           turbo_pipeline_error_t *error) {
    pipeline_runtime_track_t *track =
        pipeline_runtime_find_track(&pipeline->runtime_rtp, frame->track_id);
    rtp_packet_t parsed;
    struct rtp_payload_t handler;
    int rc;
    if (!track || frame->size > INT_MAX ||
        rtp_packet_parse(&parsed, frame->data, (int)frame->size) != 0 ||
        (int)parsed.header.payload_type != track->input_info.payload_type)
        return TURBO_MEDIA_ERR_INVALID;
    if (!track->encoder) {
        memset(&handler, 0, sizeof(handler));
        handler.alloc = pipeline_runtime_packet_alloc;
        handler.free = pipeline_runtime_packet_free;
        handler.packet = pipeline_runtime_encoded_packet;
        track->encoder = rtp_payload_encode_create(
            track->output_info.payload_type, track->output_info.codec_name,
            (uint16_t)parsed.header.sequence, parsed.header.ssrc, &handler, track);
        if (!track->encoder) return TURBO_MEDIA_ERR_NOMEM;
    }
    track->processing_error = error;
    rc = rtp_payload_decode_input(track->decoder, frame->data, (int)frame->size);
    if (rc < 0) {
        track->access_unit_size = 0;
        track->input_timestamp_valid = 0;
        track->processing_error = NULL;
        return TURBO_MEDIA_ERR_STATE;
    }
    if (track->is_h264 && parsed.header.marker) {
        rc = pipeline_runtime_emit_access_unit(
            track, track->access_unit, track->access_unit_size,
            parsed.header.timestamp);
        track->access_unit_size = 0;
        track->input_timestamp_valid = 0;
        if (rc != TURBO_MEDIA_OK) {
            track->processing_error = NULL;
            return rc;
        }
    }
    track->processing_error = NULL;
    return TURBO_MEDIA_OK;
}

static int pipeline_runtime_on_frame(const turbo_media_frame_t *frame,
                                     void *user_data) {
    turbo_pipeline_t *pipeline = (turbo_pipeline_t *)user_data;
    pipeline_runtime_rtp_t *runtime;
    pipeline_runtime_queue_entry_t *entry;
    uint8_t *slot;
    if (!pipeline || !frame || (frame->size > 0 && !frame->data))
        return TURBO_MEDIA_ERR_INVALID;
    runtime = &pipeline->runtime_rtp;
    if (!pipeline_runtime_find_track(runtime, frame->track_id))
        return TURBO_MEDIA_OK;
    sync_mutex_lock(&runtime->mutex);
    if (!runtime->accepting ||
        atomic_load_explicit(&pipeline->stop_requested,
                             memory_order_acquire)) {
        sync_mutex_unlock(&runtime->mutex);
        return TURBO_MEDIA_OK;
    }
    if (frame->size == 0 || frame->size > runtime->max_packet_bytes ||
        runtime->count == runtime->queue_capacity) {
        sync_mutex_unlock(&runtime->mutex);
        return TURBO_MEDIA_ERR_FULL;
    }
    entry = &runtime->entries[runtime->tail];
    slot = runtime->packet_slots + runtime->tail * runtime->max_packet_bytes;
    memcpy(slot, frame->data, frame->size);
    entry->frame = *frame;
    entry->frame.data = slot;
    entry->slot = runtime->tail;
    runtime->tail = (runtime->tail + 1u) % runtime->queue_capacity;
    runtime->count++;
    sync_cond_signal(&runtime->available);
    sync_mutex_unlock(&runtime->mutex);
    return TURBO_MEDIA_OK;
}

static void pipeline_runtime_delivery_terminal(int result, void *context) {
    turbo_pipeline_t *pipeline = context;
    pipeline_runtime_rtp_t *runtime = &pipeline->runtime_rtp;
    const turbo_pipeline_status_t status = result == TURBO_MEDIA_OK
        ? TURBO_PIPELINE_ESOURCEENDED
        : result == TURBO_MEDIA_ERR_FULL ? TURBO_PIPELINE_EBACKPRESSURE
        : result == TURBO_MEDIA_ERR_NOMEM ? TURBO_PIPELINE_ENOMEM : TURBO_PIPELINE_EIO;
    sync_mutex_lock(&runtime->mutex);
    runtime->accepting = 0;
    atomic_store_explicit(&runtime->async_status, status, memory_order_release);
    sync_cond_signal(&runtime->available);
    sync_mutex_unlock(&runtime->mutex);
}

static int pipeline_runtime_track_prepare(turbo_pipeline_t *pipeline,
                                          pipeline_runtime_track_t *track,
                                          pipeline_branch_t *branch,
                                          const turbo_media_track_info_t *info,
                                          size_t access_unit_capacity,
                                          turbo_pipeline_error_t *error) {
    struct rtp_payload_t handler;
    turbo_media_track_info_t output_info;
    int is_h264 = av_strcasecmp(info->codec_name, "H264") == 0;
    int is_opus = av_strcasecmp(info->codec_name, "opus") == 0;
    if (!is_h264 && !is_opus) {
        pipeline_error_set(error, TURBO_PIPELINE_ECONFIG,
                           pipeline->nodes[pipeline->demux_node].id,
                           "RTP codec '%s' is unsupported; v1 supports H264 and opus",
                           info->codec_name);
        return 0;
    }
    if (info->payload_type < 0 || info->payload_type > 127 ||
        info->clock_rate <= 0) {
        pipeline_error_set(error, TURBO_PIPELINE_ECONFIG,
                           pipeline->nodes[pipeline->demux_node].id,
                           "track %d has invalid RTP payload metadata",
                           info->track_id);
        return 0;
    }
    memset(track, 0, sizeof(*track));
    track->pipeline = pipeline;
    track->branch = branch;
    track->is_h264 = is_h264;
    track->input_track_id = info->track_id;
    track->input_info = *info;
    output_info = *info;
    if (!branch->copy &&
        !pipeline_prepare_runtime_branch(pipeline, branch, track, info,
                                         &output_info, error))
        return 0;
    track->output_info = output_info;
    track->packet_capacity =
        pipeline->runtime_rtp.max_packet_bytes > (size_t)rtp_packet_getsize()
            ? pipeline->runtime_rtp.max_packet_bytes
            : (size_t)rtp_packet_getsize();
    track->packet_buffer = (uint8_t *)malloc(track->packet_capacity);
    if (is_h264) {
        track->access_unit_capacity = access_unit_capacity;
        track->access_unit = (uint8_t *)malloc(access_unit_capacity);
    }
    if (!track->packet_buffer || (is_h264 && !track->access_unit)) {
        pipeline_error_set(error, TURBO_PIPELINE_ENOMEM,
                           pipeline->nodes[pipeline->demux_node].id,
                           "cannot allocate RTP track buffers");
        return 0;
    }
    memset(&handler, 0, sizeof(handler));
    handler.alloc = pipeline_runtime_packet_alloc;
    handler.free = pipeline_runtime_packet_free;
    handler.packet = pipeline_runtime_decoded_payload;
    track->decoder = rtp_payload_decode_create(
        info->payload_type, info->codec_name, &handler, track);
    if (!track->decoder) {
        pipeline_error_set(error, TURBO_PIPELINE_ECONFIG,
                           pipeline->nodes[pipeline->demux_node].id,
                           "cannot create RTP depacketizer for codec '%s'",
                           info->codec_name);
        return 0;
    }
    track->output_track_id = track->output_info.track_id;
    track->configured = 1;
    return 1;
}

static int pipeline_runtime_prepare(turbo_pipeline_t *pipeline,
                                    turbo_pipeline_error_t *error) {
    static const char *const source_options[] = {
        "queue_capacity", "max_packet_bytes", "max_access_unit_bytes",
        "replay_cached"};
    pipeline_runtime_rtp_t *runtime = &pipeline->runtime_rtp;
    const pipeline_node_t *source_node = &pipeline->nodes[pipeline->source_node];
    const pipeline_node_t *demux_node = &pipeline->nodes[pipeline->demux_node];
    const pipeline_node_t *mux_node = &pipeline->nodes[pipeline->mux_node];
    const pipeline_node_t *sink_node = &pipeline->nodes[pipeline->sink_node];
    turbo_media_track_metadata_t metadata[PIPELINE_RUNTIME_INPUT_TRACK_CAPACITY];
    turbo_media_source_description_t description;
    turbo_media_track_info_t output_tracks[PIPELINE_RUNTIME_TRACK_COUNT];
    size_t output_track_count = 0;
    size_t access_unit_capacity;
    size_t i;
    int audio_found = 0;
    int video_found = 0;
    int rc;
    if (!runtime->server_runtime) {
        pipeline_error_set(error, TURBO_PIPELINE_ESTATE, source_node->id,
                           "bind ServerRuntime before preparing this graph");
        return 0;
    }
    if (!pipeline_runtime_options_valid(
            source_node, source_options,
            sizeof(source_options) / sizeof(source_options[0]), error) ||
        !pipeline_runtime_options_valid(demux_node, NULL, 0, error) ||
        !pipeline_runtime_options_valid(mux_node, NULL, 0, error) ||
        !pipeline_runtime_options_valid(sink_node, NULL, 0, error) ||
        !pipeline_runtime_size_option(
            source_node, "queue_capacity",
            PIPELINE_RUNTIME_DEFAULT_QUEUE_CAPACITY,
            PIPELINE_RUNTIME_MAX_QUEUE_CAPACITY, &runtime->queue_capacity,
            error) ||
        !pipeline_runtime_size_option(
            source_node, "max_packet_bytes",
            PIPELINE_RUNTIME_DEFAULT_PACKET_BYTES,
            PIPELINE_RUNTIME_MAX_PACKET_BYTES, &runtime->max_packet_bytes,
            error) ||
        !pipeline_runtime_size_option(
            source_node, "max_access_unit_bytes",
            PIPELINE_RUNTIME_DEFAULT_ACCESS_UNIT_BYTES,
            PIPELINE_RUNTIME_MAX_ACCESS_UNIT_BYTES, &access_unit_capacity,
            error) ||
        !pipeline_runtime_bool_option(source_node, "replay_cached", 0,
                                      &runtime->replay_cached, error) ||
        !pipeline_runtime_parse_key(source_node, &runtime->input_key, error) ||
        !pipeline_runtime_parse_key(sink_node, &runtime->output_key, error))
        return 0;
    if (runtime->max_packet_bytes <= RTP_HEADER_SIZE ||
        access_unit_capacity <= PIPELINE_H264_START_CODE_SIZE) {
        pipeline_error_set(
            error, TURBO_PIPELINE_ECONFIG, source_node->id,
            "max_packet_bytes must exceed %u and max_access_unit_bytes must "
            "exceed %u",
            RTP_HEADER_SIZE, PIPELINE_H264_START_CODE_SIZE);
        return 0;
    }
    if (turbo_media_source_key_equal(&runtime->input_key,
                                     &runtime->output_key)) {
        pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, sink_node->id,
                           "Runtime input and output source keys must differ");
        return 0;
    }
    rc = turbo_media_server_runtime_describe_source(
        runtime->server_runtime, &runtime->input_key, metadata,
        PIPELINE_RUNTIME_INPUT_TRACK_CAPACITY, &description);
    if (rc != TURBO_MEDIA_OK) {
        pipeline_error_set(error, TURBO_PIPELINE_ESTATE, source_node->id,
                           "cannot describe Runtime input source (%d)", rc);
        return 0;
    }
    runtime->entries = (pipeline_runtime_queue_entry_t *)calloc(
        runtime->queue_capacity, sizeof(*runtime->entries));
    if (runtime->queue_capacity > SIZE_MAX / runtime->max_packet_bytes) {
        pipeline_error_set(error, TURBO_PIPELINE_ENOMEM, source_node->id,
                           "Runtime queue allocation overflows size_t");
        return 0;
    }
    runtime->packet_slots =
        (uint8_t *)malloc(runtime->queue_capacity * runtime->max_packet_bytes);
    if (!runtime->entries || !runtime->packet_slots) {
        pipeline_error_set(error, TURBO_PIPELINE_ENOMEM, source_node->id,
                           "cannot allocate bounded Runtime input queue");
        return 0;
    }
    sync_mutex_init(&runtime->mutex);
    sync_cond_init(&runtime->available);
    if (!runtime->mutex || !runtime->available) {
        pipeline_error_set(error, TURBO_PIPELINE_ENOMEM, source_node->id,
                           "cannot allocate Runtime input synchronization");
        return 0;
    }
    runtime->sync_initialized = 1;
    atomic_init(&runtime->async_status, TURBO_PIPELINE_OK);
    for (i = 0; i < description.track_count; ++i) {
        const turbo_media_track_metadata_t *meta = &metadata[i];
        turbo_media_track_info_t info = {
            .track_id = meta->track_id, .type = meta->type,
            .payload_type = meta->payload_type, .clock_rate = meta->clock_rate,
            .width = meta->width, .height = meta->height, .framerate = meta->framerate,
            .sample_rate = meta->sample_rate, .channels = meta->channels
        };
        memcpy(info.codec_name, meta->codec_name, sizeof(info.codec_name));
        pipeline_runtime_track_t *track;
        if (info.type == TURBO_MEDIA_TRACK_AUDIO && pipeline->audio.configured) {
            if (audio_found) {
                pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, source_node->id,
                                   "Runtime/RTP v1 supports one audio track");
                return 0;
            }
            track = &runtime->tracks[0];
            audio_found = 1;
        } else if (info.type == TURBO_MEDIA_TRACK_VIDEO &&
                   pipeline->video.configured) {
            if (video_found) {
                pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, source_node->id,
                                   "Runtime/RTP v1 supports one video track");
                return 0;
            }
            track = &runtime->tracks[1];
            video_found = 1;
        } else {
            continue;
        }
        pipeline_branch_t *branch = info.type == TURBO_MEDIA_TRACK_AUDIO
            ? &pipeline->audio : &pipeline->video;
        uint8_t *extra = NULL;
        if (branch->copy && meta->extradata_size) {
            extra = malloc(meta->extradata_size);
            if (!extra) {
                pipeline_error_set(error, TURBO_PIPELINE_ENOMEM, source_node->id,
                                   "cannot allocate codec private bytes");
                return 0;
            }
            size_t written;
            rc = turbo_media_server_runtime_copy_track_extradata(
                runtime->server_runtime, &runtime->input_key, description.generation,
                info.track_id, extra, meta->extradata_size, &written);
            if (rc != TURBO_MEDIA_OK) {
                free(extra);
                pipeline_error_set(error, TURBO_PIPELINE_ESTATE, source_node->id,
                                   "cannot copy Runtime track private bytes (%d)", rc);
                return 0;
            }
            info.extradata = extra;
            info.extradata_size = written;
        }
        const int prepared = pipeline_runtime_track_prepare(
            pipeline, track, branch, &info, access_unit_capacity, error);
        track->input_extradata = extra;
        if (!prepared) return 0;
        output_tracks[output_track_count++] = track->output_info;
    }
    if ((pipeline->audio.configured && !audio_found) ||
        (pipeline->video.configured && !video_found)) {
        pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, source_node->id,
                           "Runtime input tracks do not match graph branches");
        return 0;
    }
    const turbo_media_protocol_session_config_t publisher_config = {
        .protocol = TURBO_MEDIA_PROTOCOL_PIPELINE,
        .role = TURBO_MEDIA_PROTOCOL_ROLE_PUBLISHER, .key = runtime->output_key,
        .tracks = output_tracks, .track_count = output_track_count
    };
    rc = turbo_media_server_protocol_session_open(
        runtime->server_runtime, &publisher_config, &runtime->output_publisher);
    if (rc != TURBO_MEDIA_OK) {
        pipeline_error_set(error, TURBO_PIPELINE_ESTATE, sink_node->id,
                           "cannot admit Runtime output publisher (%d)", rc);
        return 0;
    }
    const turbo_media_protocol_session_config_t player_config = {
        .protocol = TURBO_MEDIA_PROTOCOL_PIPELINE,
        .role = TURBO_MEDIA_PROTOCOL_ROLE_PLAYER, .key = runtime->input_key,
        .source_generation = description.generation,
        .delivery = {
            .enqueue = pipeline_runtime_on_frame,
            .terminal = pipeline_runtime_delivery_terminal,
            .context = pipeline
        },
        .replay_cached = runtime->replay_cached
    };
    runtime->accepting = 1;
    rc = turbo_media_server_protocol_session_open(
        runtime->server_runtime, &player_config, &runtime->input_player);
    if (rc != TURBO_MEDIA_OK) {
        runtime->accepting = 0;
        pipeline_error_set(error, TURBO_PIPELINE_ESTATE, source_node->id,
                           "cannot admit Runtime input player (%d)", rc);
        return 0;
    }
    return 1;
}

static void pipeline_runtime_seal(pipeline_runtime_rtp_t *runtime) {
    if (!runtime->sync_initialized) return;
    sync_mutex_lock(&runtime->mutex);
    runtime->accepting = 0;
    sync_cond_broadcast(&runtime->available);
    sync_mutex_unlock(&runtime->mutex);
}

/* Only the runner or the quiescent lifecycle owner retires the sessions.
 * request_stop may seal admission but cannot discard a frame still borrowed
 * by the runner. Never hold the queue mutex across a Runtime command:
 * the media owner may be finishing an enqueue or a terminal callback. */
static void pipeline_runtime_retire(pipeline_runtime_rtp_t *runtime) {
    pipeline_runtime_seal(runtime);
    if (runtime->input_player) {
        turbo_media_server_protocol_session_close(runtime->input_player);
        runtime->input_player = NULL;
    }
    /* No runner claim and no media callback remain. Queue storage stays
     * allocated until destroy, including for concurrent request_stop calls. */
    runtime->head = runtime->tail = runtime->count = 0;
    if (runtime->output_publisher) {
        turbo_media_server_protocol_session_close(runtime->output_publisher);
        runtime->output_publisher = NULL;
    }
}

static void pipeline_runtime_release(turbo_pipeline_t *pipeline) {
    pipeline_runtime_rtp_t *runtime;
    turbo_media_server_runtime_t *server_runtime;
    size_t i;
    if (!pipeline) return;
    runtime = &pipeline->runtime_rtp;
    server_runtime = runtime->server_runtime;
    pipeline_runtime_retire(runtime);
    for (i = 0; i < PIPELINE_RUNTIME_TRACK_COUNT; ++i) {
        pipeline_runtime_track_t *track = &runtime->tracks[i];
        if (track->decoder) rtp_payload_decode_destroy(track->decoder);
        if (track->encoder) rtp_payload_encode_destroy(track->encoder);
        free(track->packet_buffer);
        free(track->access_unit);
        free(track->input_extradata);
    }
    sync_cond_destroy(&runtime->available);
    sync_mutex_destroy(&runtime->mutex);
    free(runtime->entries);
    free(runtime->packet_slots);
    memset(runtime, 0, sizeof(*runtime));
    runtime->server_runtime = server_runtime;
}

static void pipeline_branch_release(pipeline_branch_t *branch) {
    if (!branch) return;
    av_packet_free(&branch->encoded_packet);
    av_frame_free(&branch->filtered_frame);
    av_frame_free(&branch->decoded_frame);
    avfilter_graph_free(&branch->filter_graph);
    branch->filter_source = NULL;
    branch->filter_sink = NULL;
    avcodec_free_context(&branch->encoder);
    avcodec_free_context(&branch->decoder);
    branch->input_stream = NULL;
    branch->input_stream_index = -1;
}

static void pipeline_release_runtime(turbo_pipeline_t *pipeline) {
    if (!pipeline) return;
    if (pipeline->execution_mode == PIPELINE_EXECUTION_RUNTIME_RTP) {
        pipeline_runtime_release(pipeline);
        pipeline_branch_release(&pipeline->audio);
        pipeline_branch_release(&pipeline->video);
        return;
    }
    pipeline_clear_deadline(pipeline);
    {
        size_t output_index;
        for (output_index = 0; output_index < pipeline->output_count;
             ++output_index) {
            pipeline_output_t *output = &pipeline->outputs[output_index];
            av_dict_free(&output->options);
            if (output->format) {
                if (output->format->pb &&
                    !(output->format->oformat->flags & AVFMT_NOFILE))
                    avio_closep(&output->format->pb);
                avformat_free_context(output->format);
                output->format = NULL;
            }
            output->audio_stream = NULL;
            output->video_stream = NULL;
            output->header_written = 0;
        }
    }
    av_packet_free(&pipeline->input_packet);
    av_packet_free(&pipeline->output_packet);
    pipeline_branch_release(&pipeline->audio);
    pipeline_branch_release(&pipeline->video);
    if (pipeline->input) avformat_close_input(&pipeline->input);
}

static int pipeline_dictionary_add(AVDictionary **dictionary, const pipeline_node_t *node,
                                   turbo_pipeline_error_t *error) {
    size_t i;
    for (i = 0; i < node->config.option_count; ++i) {
        if (av_dict_get(*dictionary, node->config.options[i].key, NULL, 0)) {
            pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, node->id,
                               "FFmpeg option '%s' is specified more than once",
                               node->config.options[i].key);
            return 0;
        }
        if (av_dict_set(dictionary, node->config.options[i].key,
                        node->config.options[i].value, 0) < 0) {
            pipeline_error_set(error, TURBO_PIPELINE_ENOMEM, node->id,
                               "cannot allocate FFmpeg options");
            return 0;
        }
    }
    return 1;
}

static turbo_pipeline_status_t pipeline_reject_unused_option(
    const AVDictionary *dictionary, const char *node_id, const char *stage,
    turbo_pipeline_error_t *error) {
    const AVDictionaryEntry *entry = av_dict_iterate(dictionary, NULL);
    if (!entry) return TURBO_PIPELINE_OK;
    return pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, node_id,
                              "FFmpeg option '%s' was not consumed during %s", entry->key,
                              stage);
}

static int pipeline_supported_config(const AVCodec *codec, enum AVCodecConfig config,
                                     const void **values, int *count) {
    int result = avcodec_get_supported_config(NULL, codec, config, 0, values, count);
    return result >= 0;
}

static enum AVPixelFormat pipeline_choose_pixel_format(const AVCodec *codec,
                                                       enum AVPixelFormat preferred) {
    const enum AVPixelFormat *formats = NULL;
    int count = 0;
    int i;
    if (!pipeline_supported_config(codec, AV_CODEC_CONFIG_PIX_FORMAT,
                                   (const void **)&formats, &count) ||
        !formats || count == 0)
        return preferred != AV_PIX_FMT_NONE ? preferred : AV_PIX_FMT_YUV420P;
    for (i = 0; i < count; ++i)
        if (formats[i] == preferred) return preferred;
    return formats[0];
}

static enum AVSampleFormat pipeline_choose_sample_format(const AVCodec *codec,
                                                         enum AVSampleFormat preferred) {
    const enum AVSampleFormat *formats = NULL;
    int count = 0;
    int i;
    if (!pipeline_supported_config(codec, AV_CODEC_CONFIG_SAMPLE_FORMAT,
                                   (const void **)&formats, &count) ||
        !formats || count == 0)
        return preferred != AV_SAMPLE_FMT_NONE ? preferred : AV_SAMPLE_FMT_FLTP;
    for (i = 0; i < count; ++i)
        if (formats[i] == preferred) return preferred;
    return formats[0];
}

static int pipeline_choose_sample_rate(const AVCodec *codec, int preferred) {
    const int *rates = NULL;
    int count = 0;
    int i;
    if (!pipeline_supported_config(codec, AV_CODEC_CONFIG_SAMPLE_RATE,
                                   (const void **)&rates, &count) ||
        !rates || count == 0)
        return preferred > 0 ? preferred : 48000;
    for (i = 0; i < count; ++i)
        if (rates[i] == preferred) return preferred;
    return rates[0];
}

static int pipeline_choose_channel_layout(const AVCodec *codec,
                                          const AVChannelLayout *preferred,
                                          AVChannelLayout *chosen) {
    const AVChannelLayout *layouts = NULL;
    int count = 0;
    int i;
    if (!pipeline_supported_config(codec, AV_CODEC_CONFIG_CHANNEL_LAYOUT,
                                   (const void **)&layouts, &count) ||
        !layouts || count == 0)
        return av_channel_layout_copy(chosen, preferred) >= 0;
    for (i = 0; i < count; ++i) {
        if (av_channel_layout_compare(&layouts[i], preferred) == 0)
            return av_channel_layout_copy(chosen, preferred) >= 0;
    }
    return av_channel_layout_copy(chosen, &layouts[0]) >= 0;
}

static int pipeline_open_decoder(turbo_pipeline_t *pipeline, pipeline_branch_t *branch,
                                 turbo_pipeline_error_t *error) {
    const AVCodec *decoder;
    const pipeline_node_t *node = &pipeline->nodes[branch->decoder_node];
    AVDictionary *options = NULL;
    int result;
    decoder = avcodec_find_decoder(branch->input_stream->codecpar->codec_id);
    if (!decoder) {
        pipeline_error_set(error, TURBO_PIPELINE_EFFMPEG, node->id,
                           "no FFmpeg decoder for input codec");
        return 0;
    }
    branch->decoder = avcodec_alloc_context3(decoder);
    if (!branch->decoder) {
        pipeline_error_set(error, TURBO_PIPELINE_ENOMEM, node->id,
                           "cannot allocate decoder context");
        return 0;
    }
    result = avcodec_parameters_to_context(branch->decoder,
                                           branch->input_stream->codecpar);
    if (result < 0) {
        pipeline_ffmpeg_error(error, node->id, "copy decoder parameters", result);
        return 0;
    }
    branch->decoder->pkt_timebase = branch->input_stream->time_base;
    if (!pipeline_dictionary_add(&options, node, error)) {
        av_dict_free(&options);
        return 0;
    }
    result = avcodec_open2(branch->decoder, decoder, &options);
    if (result < 0) {
        pipeline_ffmpeg_error(error, node->id, "open decoder", result);
        av_dict_free(&options);
        return 0;
    }
    if (pipeline_reject_unused_option(options, node->id, "decoder open", error) !=
        TURBO_PIPELINE_OK) {
        av_dict_free(&options);
        return 0;
    }
    av_dict_free(&options);
    return 1;
}

static int pipeline_open_runtime_decoder(
    turbo_pipeline_t *pipeline, pipeline_branch_t *branch,
    const turbo_media_track_info_t *info, turbo_pipeline_error_t *error) {
    const pipeline_node_t *node = &pipeline->nodes[branch->decoder_node];
    enum AVCodecID codec_id =
        branch->media_type == AVMEDIA_TYPE_VIDEO ? AV_CODEC_ID_H264
                                                 : AV_CODEC_ID_OPUS;
    const AVCodec *decoder = avcodec_find_decoder(codec_id);
    AVDictionary *options = NULL;
    int result;
    if (!decoder || decoder->type != branch->media_type) {
        pipeline_error_set(error, TURBO_PIPELINE_EFFMPEG, node->id,
                           "no FFmpeg decoder for Runtime RTP codec '%s'",
                           info->codec_name);
        return 0;
    }
    branch->decoder = avcodec_alloc_context3(decoder);
    if (!branch->decoder) {
        pipeline_error_set(error, TURBO_PIPELINE_ENOMEM, node->id,
                           "cannot allocate Runtime decoder context");
        return 0;
    }
    branch->input_time_base = (AVRational){1, info->clock_rate};
    branch->decoder->pkt_timebase = branch->input_time_base;
    branch->decoder->time_base = branch->input_time_base;
    if (branch->media_type == AVMEDIA_TYPE_AUDIO) {
        int channels = info->channels > 0 ? info->channels : 2;
        branch->decoder->sample_rate =
            info->sample_rate > 0 ? info->sample_rate : info->clock_rate;
        av_channel_layout_default(&branch->decoder->ch_layout, channels);
    }
    if (!pipeline_dictionary_add(&options, node, error)) {
        av_dict_free(&options);
        return 0;
    }
    result = avcodec_open2(branch->decoder, decoder, &options);
    if (result < 0) {
        pipeline_ffmpeg_error(error, node->id, "open Runtime decoder", result);
        av_dict_free(&options);
        return 0;
    }
    if (pipeline_reject_unused_option(options, node->id,
                                      "Runtime decoder open", error) !=
        TURBO_PIPELINE_OK) {
        av_dict_free(&options);
        return 0;
    }
    av_dict_free(&options);
    return 1;
}

static int pipeline_video_dimensions(const turbo_pipeline_t *pipeline,
                                     const pipeline_branch_t *branch,
                                     int input_width, int input_height,
                                     int *width, int *height,
                                     turbo_pipeline_error_t *error) {
    const pipeline_node_t *node = &pipeline->nodes[branch->encoder_node];
    const pipeline_node_config_t *config = &node->config;
    if (!pipeline->compositor) {
        *width = config->width > 0 ? config->width : input_width;
        *height = config->height > 0 ? config->height : input_height;
        return 1;
    }
    pipeline_compositor_canvas(pipeline->compositor, width, height);
    if ((config->width > 0 && config->width != *width) ||
        (config->height > 0 && config->height != *height)) {
        pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, node->id,
                           "encoder dimensions differ from the compositor canvas");
        return 0;
    }
    return 1;
}

static int pipeline_configure_video_encoder(turbo_pipeline_t *pipeline,
                                            pipeline_branch_t *branch,
                                            const AVCodec *encoder,
                                            const AVFrame *first_frame,
                                            turbo_pipeline_error_t *error) {
    const pipeline_node_config_t *config =
        &pipeline->nodes[branch->encoder_node].config;
    AVRational frame_rate = {0, 1};
    int input_width = first_frame ? first_frame->width : branch->decoder->width;
    int input_height = first_frame ? first_frame->height : branch->decoder->height;
    enum AVPixelFormat input_format =
        first_frame ? (enum AVPixelFormat)first_frame->format
                    : branch->decoder->pix_fmt;
    AVRational input_aspect =
        first_frame ? first_frame->sample_aspect_ratio
                    : branch->decoder->sample_aspect_ratio;
    if (pipeline->input && branch->input_stream)
        frame_rate =
            av_guess_frame_rate(pipeline->input, branch->input_stream, NULL);
    else if (branch->runtime_track && branch->runtime_track->input_info.framerate > 0)
        frame_rate = (AVRational){branch->runtime_track->input_info.framerate, 1};
    if (config->frame_rate > 0) frame_rate = (AVRational){config->frame_rate, 1};
    if (frame_rate.num <= 0 || frame_rate.den <= 0) frame_rate = (AVRational){25, 1};
    if (!pipeline_video_dimensions(pipeline, branch, input_width, input_height,
                                   &branch->encoder->width, &branch->encoder->height, error))
        return 0;
    if (pipeline->compositor) {
        branch->encoder->colorspace = AVCOL_SPC_BT709;
        branch->encoder->color_range = AVCOL_RANGE_MPEG;
        branch->encoder->color_primaries = AVCOL_PRI_BT709;
        branch->encoder->color_trc = AVCOL_TRC_BT709;
        input_aspect = (AVRational){1, 1};
    }
    if (branch->encoder->width <= 0 || branch->encoder->height <= 0) {
        pipeline_error_set(error, TURBO_PIPELINE_ECONFIG,
                           pipeline->nodes[branch->encoder_node].id,
                           "video width and height are unavailable");
        return 0;
    }
    branch->encoder->framerate = frame_rate;
    branch->encoder->time_base = av_inv_q(frame_rate);
    if (config->frame_rate == 0 && branch->input_time_base.num > 0 &&
        branch->input_time_base.den > 0) {
        branch->encoder->time_base = branch->input_time_base;
        if (encoder->id == AV_CODEC_ID_MPEG4) {
            /* MPEG-4 Part 2 stores the time-increment resolution in 16 bits. */
            av_reduce(&branch->encoder->time_base.num, &branch->encoder->time_base.den,
                      branch->input_time_base.num, branch->input_time_base.den, UINT16_MAX);
        }
    }
    branch->encoder->pix_fmt =
        pipeline_choose_pixel_format(
            encoder, pipeline->video_editor ? AV_PIX_FMT_YUV420P : input_format);
    if (pipeline->video_editor && branch->encoder->pix_fmt != AV_PIX_FMT_YUV420P) {
        pipeline_error_set(error, TURBO_PIPELINE_ECONFIG,
                           pipeline->nodes[branch->encoder_node].id,
                           "video frame editing requires a YUV420P encoder format");
        return 0;
    }
    branch->encoder->bit_rate = config->bitrate;
    branch->encoder->gop_size = config->gop_frames;
    branch->encoder->sample_aspect_ratio = input_aspect;
    return 1;
}

static int pipeline_configure_audio_encoder(turbo_pipeline_t *pipeline,
                                            pipeline_branch_t *branch,
                                            const AVCodec *encoder,
                                            const AVFrame *first_frame,
                                            turbo_pipeline_error_t *error) {
    const pipeline_node_config_t *config =
        &pipeline->nodes[branch->encoder_node].config;
    AVChannelLayout preferred = {0};
    const AVChannelLayout *input_layout =
        first_frame && first_frame->ch_layout.nb_channels > 0
            ? &first_frame->ch_layout
            : &branch->decoder->ch_layout;
    int input_sample_rate =
        first_frame && first_frame->sample_rate > 0
            ? first_frame->sample_rate
            : branch->decoder->sample_rate;
    enum AVSampleFormat input_sample_format =
        first_frame ? (enum AVSampleFormat)first_frame->format
                    : branch->decoder->sample_fmt;
    int channels =
        config->channels > 0 ? config->channels : input_layout->nb_channels;
    if (channels <= 0) channels = 2;
    if (config->channels > 0 ||
        input_layout->nb_channels <= 0) {
        av_channel_layout_default(&preferred, channels);
    } else if (av_channel_layout_copy(&preferred, input_layout) < 0) {
        pipeline_error_set(error, TURBO_PIPELINE_ENOMEM,
                           pipeline->nodes[branch->encoder_node].id,
                           "cannot copy audio channel layout");
        return 0;
    }
    branch->encoder->sample_rate = pipeline_choose_sample_rate(
        encoder,
        config->sample_rate > 0 ? config->sample_rate : input_sample_rate);
    branch->encoder->sample_fmt =
        pipeline_choose_sample_format(encoder, input_sample_format);
    if (!pipeline_choose_channel_layout(encoder, &preferred,
                                        &branch->encoder->ch_layout)) {
        av_channel_layout_uninit(&preferred);
        pipeline_error_set(error, TURBO_PIPELINE_ENOMEM,
                           pipeline->nodes[branch->encoder_node].id,
                           "cannot select audio channel layout");
        return 0;
    }
    av_channel_layout_uninit(&preferred);
    branch->encoder->time_base = (AVRational){1, branch->encoder->sample_rate};
    branch->encoder->bit_rate = config->bitrate;
    return 1;
}

static int pipeline_open_encoder(turbo_pipeline_t *pipeline, pipeline_branch_t *branch,
                                 const AVFrame *first_frame,
                                 turbo_pipeline_error_t *error) {
    const pipeline_node_t *node = &pipeline->nodes[branch->encoder_node];
    const AVCodec *encoder = avcodec_find_encoder_by_name(node->config.codec);
    AVDictionary *options = NULL;
    size_t output_index;
    int result;
    if (!encoder || encoder->type != branch->media_type) {
        pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, node->id,
                           "FFmpeg encoder '%s' is unavailable or has the wrong media type",
                           node->config.codec);
        return 0;
    }
    branch->encoder = avcodec_alloc_context3(encoder);
    if (!branch->encoder) {
        pipeline_error_set(error, TURBO_PIPELINE_ENOMEM, node->id,
                           "cannot allocate encoder context");
        return 0;
    }
    if (branch->media_type == AVMEDIA_TYPE_VIDEO) {
        if (!pipeline_configure_video_encoder(pipeline, branch, encoder,
                                              first_frame, error))
            return 0;
    } else if (!pipeline_configure_audio_encoder(pipeline, branch, encoder,
                                                 first_frame, error)) {
        return 0;
    }
    for (output_index = 0; output_index < pipeline->output_count;
         ++output_index) {
        AVFormatContext *format = pipeline->outputs[output_index].format;
        if (format && (format->oformat->flags & AVFMT_GLOBALHEADER)) {
            branch->encoder->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
            break;
        }
    }
    if (!pipeline_dictionary_add(&options, node, error)) {
        av_dict_free(&options);
        return 0;
    }
    result = avcodec_open2(branch->encoder, encoder, &options);
    if (result < 0) {
        pipeline_ffmpeg_error(error, node->id, "open encoder", result);
        av_dict_free(&options);
        return 0;
    }
    if (pipeline_reject_unused_option(options, node->id, "encoder open", error) !=
        TURBO_PIPELINE_OK) {
        av_dict_free(&options);
        return 0;
    }
    av_dict_free(&options);
    if (pipeline->compositor && branch->media_type == AVMEDIA_TYPE_VIDEO &&
        (branch->encoder->pix_fmt != AV_PIX_FMT_YUV420P ||
         branch->encoder->colorspace != AVCOL_SPC_BT709 ||
         branch->encoder->color_range != AVCOL_RANGE_MPEG ||
         branch->encoder->color_primaries != AVCOL_PRI_BT709 ||
         branch->encoder->color_trc != AVCOL_TRC_BT709)) {
        pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, node->id,
                           "encoder options changed the compositor output format");
        return 0;
    }
    return 1;
}

static int pipeline_prepare_runtime_branch(
    turbo_pipeline_t *pipeline, pipeline_branch_t *branch,
    pipeline_runtime_track_t *track, const turbo_media_track_info_t *input_info,
    turbo_media_track_info_t *output_info, turbo_pipeline_error_t *error) {
    const pipeline_node_t *encoder_node =
        &pipeline->nodes[branch->encoder_node];
    const AVCodec *encoder =
        avcodec_find_encoder_by_name(encoder_node->config.codec);
    enum AVCodecID required_codec =
        branch->media_type == AVMEDIA_TYPE_VIDEO ? AV_CODEC_ID_H264
                                                 : AV_CODEC_ID_OPUS;
    const char *rtp_codec =
        branch->media_type == AVMEDIA_TYPE_VIDEO ? "H264" : "opus";
    int clock_rate =
        branch->media_type == AVMEDIA_TYPE_VIDEO ? 90000 : 48000;
    if (!encoder || encoder->type != branch->media_type) {
        pipeline_error_set(
            error, TURBO_PIPELINE_ECONFIG, encoder_node->id,
            "FFmpeg encoder '%s' is unavailable or has the wrong media type",
            encoder_node->config.codec);
        return 0;
    }
    if (encoder->id != required_codec) {
        pipeline_error_set(
            error, TURBO_PIPELINE_ECONFIG, encoder_node->id,
            "Runtime/RTP transcode output must use %s; encoder '%s' produces %s",
            rtp_codec, encoder_node->config.codec,
            avcodec_get_name(encoder->id));
        return 0;
    }
    branch->runtime_track = track;
    if (!pipeline_open_runtime_decoder(pipeline, branch, input_info, error))
        return 0;
    branch->decoded_frame = av_frame_alloc();
    branch->filtered_frame = av_frame_alloc();
    branch->encoded_packet = av_packet_alloc();
    if (!branch->decoded_frame || !branch->filtered_frame ||
        !branch->encoded_packet) {
        pipeline_error_set(error, TURBO_PIPELINE_ENOMEM, encoder_node->id,
                           "cannot allocate Runtime transcode frames or packet");
        return 0;
    }
    *output_info = *input_info;
    memset(output_info->codec_name, 0, sizeof(output_info->codec_name));
    av_strlcpy(output_info->codec_name, rtp_codec,
               sizeof(output_info->codec_name));
    output_info->clock_rate = clock_rate;
    output_info->extradata = NULL;
    output_info->extradata_size = 0;
    if (branch->media_type == AVMEDIA_TYPE_AUDIO) {
        const pipeline_node_config_t *config = &encoder_node->config;
        output_info->sample_rate =
            config->sample_rate > 0 ? config->sample_rate : clock_rate;
        output_info->channels =
            config->channels > 0 ? config->channels
                                 : (input_info->channels > 0
                                        ? input_info->channels
                                        : 2);
    } else {
        const pipeline_node_config_t *config = &encoder_node->config;
        if (!pipeline_video_dimensions(pipeline, branch, input_info->width, input_info->height,
                                      &output_info->width, &output_info->height, error))
            return 0;
        if (config->frame_rate > 0)
            output_info->framerate = config->frame_rate;
    }
    return 1;
}

static int pipeline_prepare_branch(turbo_pipeline_t *pipeline, pipeline_branch_t *branch,
                                   turbo_pipeline_error_t *error) {
    const char *media = av_get_media_type_string(branch->media_type);
    int stream_index;
    if (!branch->configured) return 1;
    stream_index = av_find_best_stream(pipeline->input, branch->media_type, -1, -1, NULL, 0);
    if (stream_index < 0) {
        pipeline_ffmpeg_error(error, pipeline->nodes[pipeline->demux_node].id,
                              media ? media : "find input stream", stream_index);
        return 0;
    }
    branch->input_stream_index = stream_index;
    branch->input_stream = pipeline->input->streams[stream_index];
    branch->input_time_base = branch->input_stream->time_base;
    if (branch->copy) return 1;
    if (!pipeline_open_decoder(pipeline, branch, error) ||
        !pipeline_open_encoder(pipeline, branch, NULL, error))
        return 0;
    branch->decoded_frame = av_frame_alloc();
    branch->filtered_frame = av_frame_alloc();
    branch->encoded_packet = av_packet_alloc();
    if (!branch->decoded_frame || !branch->filtered_frame || !branch->encoded_packet) {
        pipeline_error_set(error, TURBO_PIPELINE_ENOMEM,
                           pipeline->nodes[branch->encoder_node].id,
                           "cannot allocate transcode frames or packet");
        return 0;
    }
    return 1;
}

static int pipeline_prepare_output_stream(turbo_pipeline_t *pipeline,
                                          pipeline_output_t *output,
                                          pipeline_branch_t *branch,
                                          turbo_pipeline_error_t *error) {
    AVStream **stream_slot;
    AVStream *stream;
    const char *media;
    int result;
    if (!branch->configured) return 1;
    media = av_get_media_type_string(branch->media_type);
    stream_slot = branch->media_type == AVMEDIA_TYPE_AUDIO
                      ? &output->audio_stream
                      : &output->video_stream;
    stream = avformat_new_stream(output->format, NULL);
    if (!stream) {
        pipeline_error_set(error, TURBO_PIPELINE_ENOMEM,
                           pipeline->nodes[output->mux_node].id,
                           "cannot allocate %s output stream", media);
        return 0;
    }
    *stream_slot = stream;
    if (branch->copy) {
        result = avcodec_parameters_copy(stream->codecpar,
                                         branch->input_stream->codecpar);
        if (result < 0) {
            pipeline_ffmpeg_error(error,
                                  pipeline->nodes[output->mux_node].id,
                                  "copy stream parameters", result);
            return 0;
        }
        stream->codecpar->codec_tag = 0;
        stream->time_base = branch->input_stream->time_base;
        return 1;
    }
    result = avcodec_parameters_from_context(stream->codecpar, branch->encoder);
    if (result < 0) {
        pipeline_ffmpeg_error(error,
                              pipeline->nodes[output->mux_node].id,
                              "export encoder parameters", result);
        return 0;
    }
    stream->time_base = branch->encoder->time_base;
    return 1;
}

static int pipeline_open_input(turbo_pipeline_t *pipeline,
                               turbo_pipeline_error_t *error) {
    const pipeline_node_t *source = &pipeline->nodes[pipeline->source_node];
    const pipeline_node_t *demux = &pipeline->nodes[pipeline->demux_node];
    const AVInputFormat *input_format = NULL;
    AVDictionary *options = NULL;
    int result;
    if (demux->config.format[0]) {
        input_format = av_find_input_format(demux->config.format);
        if (!input_format) {
            pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, demux->id,
                               "FFmpeg input format '%s' is unavailable",
                               demux->config.format);
            return 0;
        }
    }
    pipeline->input = avformat_alloc_context();
    if (!pipeline->input) {
        pipeline_error_set(error, TURBO_PIPELINE_ENOMEM, source->id,
                           "cannot allocate input context");
        return 0;
    }
    pipeline->input->interrupt_callback.callback = pipeline_interrupt;
    pipeline->input->interrupt_callback.opaque = pipeline;
    if (!pipeline_dictionary_add(&options, source, error) ||
        !pipeline_dictionary_add(&options, demux, error)) {
        av_dict_free(&options);
        return 0;
    }
    pipeline_set_deadline(pipeline, pipeline->open_timeout_ms);
    result = avformat_open_input(&pipeline->input, source->config.url, input_format, &options);
    pipeline_clear_deadline(pipeline);
    if (result < 0) {
        pipeline_ffmpeg_error(error, source->id, "open input", result);
        av_dict_free(&options);
        return 0;
    }
    if (pipeline_reject_unused_option(options, source->id, "input open", error) !=
        TURBO_PIPELINE_OK) {
        av_dict_free(&options);
        return 0;
    }
    av_dict_free(&options);
    pipeline_set_deadline(pipeline, pipeline->open_timeout_ms);
    result = avformat_find_stream_info(pipeline->input, NULL);
    pipeline_clear_deadline(pipeline);
    if (result < 0) {
        pipeline_ffmpeg_error(error, demux->id, "read stream information", result);
        return 0;
    }
    return 1;
}

static int pipeline_prepare_output(turbo_pipeline_t *pipeline,
                                   turbo_pipeline_error_t *error) {
    size_t output_index;
    int result;
    for (output_index = 0; output_index < pipeline->output_count;
         ++output_index) {
        pipeline_output_t *output = &pipeline->outputs[output_index];
        const pipeline_node_t *mux = &pipeline->nodes[output->mux_node];
        const pipeline_node_t *sink = &pipeline->nodes[output->sink_node];
        result = avformat_alloc_output_context2(
            &output->format, NULL,
            mux->config.format[0] ? mux->config.format : NULL,
            sink->config.url);
        if (result < 0 || !output->format) {
            pipeline_ffmpeg_error(error, mux->id, "allocate output context",
                                  result < 0 ? result : AVERROR(EINVAL));
            return 0;
        }
        /* Cross-container stream copy still needs codec framing adaptation. */
        output->format->flags |= AVFMT_FLAG_AUTO_BSF;
        output->format->interrupt_callback.callback = pipeline_interrupt;
        output->format->interrupt_callback.opaque = pipeline;
        if (!pipeline_dictionary_add(&output->options, sink, error) ||
            !pipeline_dictionary_add(&output->options, mux, error))
            return 0;
    }
    if (!pipeline_prepare_branch(pipeline, &pipeline->audio, error) ||
        !pipeline_prepare_branch(pipeline, &pipeline->video, error))
        return 0;
    for (output_index = 0; output_index < pipeline->output_count;
         ++output_index) {
        pipeline_output_t *output = &pipeline->outputs[output_index];
        const pipeline_node_t *sink = &pipeline->nodes[output->sink_node];
        if (!pipeline_prepare_output_stream(pipeline, output, &pipeline->audio,
                                            error) ||
            !pipeline_prepare_output_stream(pipeline, output, &pipeline->video,
                                            error))
            return 0;
        if (!(output->format->oformat->flags & AVFMT_NOFILE)) {
            pipeline_set_deadline(pipeline, pipeline->open_timeout_ms);
            result = avio_open2(&output->format->pb, sink->config.url,
                                AVIO_FLAG_WRITE,
                                &output->format->interrupt_callback,
                                &output->options);
            pipeline_clear_deadline(pipeline);
            if (result < 0) {
                pipeline_ffmpeg_error(error, sink->id, "open output", result);
                return 0;
            }
        }
    }
    return 1;
}

turbo_pipeline_t *turbo_pipeline_create_from_yaml(const char *yaml, size_t yaml_size,
                                                   turbo_pipeline_error_t *error) {
    turbo_pipeline_t *pipeline;
    pipeline_error_clear(error);
    if (!yaml || yaml_size == 0) {
        pipeline_error_set(error, TURBO_PIPELINE_EINVAL, NULL,
                           "yaml and yaml_size are required");
        return NULL;
    }
    pipeline = (turbo_pipeline_t *)calloc(1, sizeof(*pipeline));
    if (!pipeline) {
        pipeline_error_set(error, TURBO_PIPELINE_ENOMEM, NULL,
                           "cannot allocate pipeline");
        return NULL;
    }
    pipeline->source_node = -1;
    pipeline->demux_node = -1;
    pipeline->mux_node = -1;
    pipeline->sink_node = -1;
    pipeline->audio.input_stream_index = -1;
    pipeline->video.input_stream_index = -1;
    atomic_init(&pipeline->state, TURBO_PIPELINE_STATE_CREATED);
    atomic_init(&pipeline->stop_requested, 0);
    atomic_init(&pipeline->io_deadline_us, 0);
    atomic_init(&pipeline->packets_read, 0);
    atomic_init(&pipeline->packets_written, 0);
    atomic_init(&pipeline->frames_decoded, 0);
    atomic_init(&pipeline->frames_encoded, 0);
    atomic_init(&pipeline->bytes_read, 0);
    atomic_init(&pipeline->bytes_written, 0);
    if (!pipeline_validate_yaml_shape(yaml, yaml_size, error) ||
        !pipeline_read_yaml(pipeline, yaml, yaml_size, error) ||
        !pipeline_validate_graph(pipeline, error)) {
        free(pipeline);
        return NULL;
    }
    return pipeline;
}

turbo_pipeline_status_t turbo_pipeline_bind_server_runtime(
    turbo_pipeline_t *pipeline,
    turbo_media_server_runtime_t *runtime,
    turbo_pipeline_error_t *error) {
    pipeline_error_clear(error);
    if (!pipeline || !runtime)
        return pipeline_error_set(error, TURBO_PIPELINE_EINVAL, NULL,
                                  "pipeline and ServerRuntime are required");
    if (atomic_load_explicit(&pipeline->state, memory_order_acquire) !=
        TURBO_PIPELINE_STATE_CREATED)
        return pipeline_error_set(error, TURBO_PIPELINE_ESTATE, NULL,
                                  "ServerRuntime binding requires CREATED state");
    if (pipeline->execution_mode != PIPELINE_EXECUTION_RUNTIME_RTP)
        return pipeline_error_set(
            error, TURBO_PIPELINE_ESTATE, NULL,
            "ServerRuntime can only be bound to a Runtime/RTP graph");
    pipeline->runtime_rtp.server_runtime = runtime;
    return TURBO_PIPELINE_OK;
}

turbo_pipeline_status_t turbo_pipeline_set_video_frame_editor(
    turbo_pipeline_t *pipeline, turbo_pipeline_video_frame_editor_fn editor,
    void *context, turbo_pipeline_error_t *error) {
    pipeline_error_clear(error);
    if (!pipeline)
        return pipeline_error_set(error, TURBO_PIPELINE_EINVAL, NULL,
                                  "pipeline is required");
    if (atomic_load_explicit(&pipeline->state, memory_order_acquire) !=
        TURBO_PIPELINE_STATE_CREATED || pipeline->compositor)
        return pipeline_error_set(error, TURBO_PIPELINE_ESTATE, NULL,
                                  "video editor binding requires CREATED state and no compositor");
    if (editor && (!pipeline->video.configured || pipeline->video.copy))
        return pipeline_error_set(error, TURBO_PIPELINE_EGRAPH, NULL,
                                  "video frame editing requires a video transcode branch");
    pipeline->video_editor = editor;
    pipeline->video_editor_context = editor ? context : NULL;
    return TURBO_PIPELINE_OK;
}

turbo_pipeline_status_t turbo_pipeline_bind_compositor(
    turbo_pipeline_t *pipeline, turbo_pipeline_compositor_t *compositor,
    turbo_pipeline_error_t *error) {
    pipeline_error_clear(error);
    if (!pipeline || !compositor)
        return pipeline_error_set(error, TURBO_PIPELINE_EINVAL, NULL,
                                  "pipeline and compositor are required");
    if (atomic_load_explicit(&pipeline->state, memory_order_acquire) !=
        TURBO_PIPELINE_STATE_CREATED || pipeline->video_editor)
        return pipeline_error_set(error, TURBO_PIPELINE_ESTATE, NULL,
                                  "compositor binding requires CREATED state and a free editor slot");
    if (!pipeline->video.configured || pipeline->video.copy)
        return pipeline_error_set(error, TURBO_PIPELINE_EGRAPH, NULL,
                                  "compositing requires a video transcode branch");
    if (!pipeline_compositor_claim(compositor))
        return pipeline_error_set(error, TURBO_PIPELINE_ESTATE, NULL,
                                  "compositor is already bound or closed");
    pipeline->compositor = compositor;
    pipeline->video_editor = pipeline_compositor_render;
    pipeline->video_editor_context = compositor;
    return TURBO_PIPELINE_OK;
}

turbo_pipeline_status_t turbo_pipeline_prepare(turbo_pipeline_t *pipeline,
                                               turbo_pipeline_error_t *error) {
    turbo_pipeline_error_t local_error;
    if (!error && pipeline && pipeline->video_editor) error = &local_error;
    pipeline_error_clear(error);
    if (!pipeline)
        return pipeline_error_set(error, TURBO_PIPELINE_EINVAL, NULL,
                                  "pipeline is required");
    if (atomic_load_explicit(&pipeline->state, memory_order_acquire) !=
        TURBO_PIPELINE_STATE_CREATED)
        return pipeline_error_set(error, TURBO_PIPELINE_ESTATE, NULL,
                                  "prepare requires CREATED state");
    atomic_store_explicit(&pipeline->stop_requested, 0, memory_order_release);
    if (pipeline->execution_mode == PIPELINE_EXECUTION_RUNTIME_RTP) {
        if (!pipeline_runtime_prepare(pipeline, error)) {
            pipeline_release_runtime(pipeline);
            atomic_store_explicit(&pipeline->state, TURBO_PIPELINE_STATE_FAILED,
                                  memory_order_release);
            return error ? error->code : TURBO_PIPELINE_ESTATE;
        }
        atomic_store_explicit(&pipeline->state, TURBO_PIPELINE_STATE_PREPARED,
                              memory_order_release);
        return TURBO_PIPELINE_OK;
    }
    if (avformat_network_init() < 0) {
        atomic_store_explicit(&pipeline->state, TURBO_PIPELINE_STATE_FAILED,
                              memory_order_release);
        return pipeline_error_set(error, TURBO_PIPELINE_EFFMPEG, NULL,
                                  "FFmpeg network initialization failed");
    }
    if (!pipeline_open_input(pipeline, error) ||
        !pipeline_prepare_output(pipeline, error)) {
        pipeline_release_runtime(pipeline);
        atomic_store_explicit(&pipeline->state, TURBO_PIPELINE_STATE_FAILED,
                              memory_order_release);
        return error ? error->code : TURBO_PIPELINE_EFFMPEG;
    }
    pipeline->input_packet = av_packet_alloc();
    pipeline->output_packet = av_packet_alloc();
    if (!pipeline->input_packet || !pipeline->output_packet) {
        pipeline_release_runtime(pipeline);
        atomic_store_explicit(&pipeline->state, TURBO_PIPELINE_STATE_FAILED,
                              memory_order_release);
        return pipeline_error_set(error, TURBO_PIPELINE_ENOMEM, NULL,
                                  "cannot allocate pipeline packets");
    }
    atomic_store_explicit(&pipeline->state, TURBO_PIPELINE_STATE_PREPARED,
                          memory_order_release);
    return TURBO_PIPELINE_OK;
}

static int pipeline_filter_init(turbo_pipeline_t *pipeline, pipeline_branch_t *branch,
                                const AVFrame *frame, turbo_pipeline_error_t *error) {
    const AVFilter *source_filter;
    const AVFilter *sink_filter;
    const char *user_filters = NULL;
    const char *source_name;
    const char *sink_name;
    const char *node_id;
    char source_args[512];
    char filter_description[1536];
    char layout_name[128];
    AVFilterInOut *inputs = NULL;
    AVFilterInOut *outputs = NULL;
    AVRational time_base = branch->input_time_base;
    int result;

    if (branch->filter_graph) return 1;
    if (branch->filter_node >= 0) {
        user_filters = pipeline->nodes[branch->filter_node].config.filters;
        node_id = pipeline->nodes[branch->filter_node].id;
    } else {
        node_id = pipeline->nodes[branch->encoder_node].id;
    }
    branch->filter_graph = avfilter_graph_alloc();
    if (!branch->filter_graph) {
        pipeline_error_set(error, TURBO_PIPELINE_ENOMEM, node_id,
                           "cannot allocate filter graph");
        return 0;
    }

    if (branch->media_type == AVMEDIA_TYPE_VIDEO) {
        int frame_rate = pipeline->nodes[branch->encoder_node].config.frame_rate;
        const char *pixel_format = av_get_pix_fmt_name(branch->encoder->pix_fmt);
        AVRational aspect = frame->sample_aspect_ratio.num > 0
                                ? frame->sample_aspect_ratio
                                : (AVRational){1, 1};
        source_name = "buffer";
        sink_name = "buffersink";
        source_filter = avfilter_get_by_name(source_name);
        sink_filter = avfilter_get_by_name(sink_name);
        result = snprintf(source_args, sizeof(source_args),
                          "video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:"
                          "pixel_aspect=%d/%d",
                          frame->width, frame->height, frame->format, time_base.num,
                          time_base.den, aspect.num, aspect.den);
        if (!pixel_format || result < 0 || (size_t)result >= sizeof(source_args)) {
            pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, node_id,
                               "cannot describe video filter input");
            goto fail;
        }
        if (pipeline->compositor) {
            const char *filters = user_filters && user_filters[0] ? user_filters : "null";
            int tile_width, tile_height;
            if (pipeline_compositor_main_tile(pipeline->compositor, &tile_width, &tile_height)) {
                result = snprintf(filter_description, sizeof(filter_description),
                    "format=yuv420p,colorspace=all=bt709:range=tv:format=yuv420p,"
                    "%s,scale=%d:%d:force_original_aspect_ratio=decrease:"
                    "force_divisible_by=2:reset_sar=1,format=yuv420p,"
                    "pad=%d:%d:trunc((%d-iw)/4)*2:trunc((%d-ih)/4)*2:color=black,setsar=1",
                    filters, tile_width, tile_height, branch->encoder->width,
                    branch->encoder->height, tile_width, tile_height);
            } else {
                result = snprintf(filter_description, sizeof(filter_description),
                    "format=yuv420p,colorspace=all=bt709:range=tv:format=yuv420p,"
                    "%s,scale=%d:%d,format=yuv420p,setsar=1",
                    filters, branch->encoder->width, branch->encoder->height);
            }
        } else {
            result = snprintf(filter_description, sizeof(filter_description), "%s,format=%s",
                              user_filters && user_filters[0] ? user_filters : "null",
                              pixel_format);
        }
        if (frame_rate > 0 && result >= 0 && (size_t)result < sizeof(filter_description)) {
            int offset = result;
            result = snprintf(filter_description + offset, sizeof(filter_description) - offset,
                              ",fps=%d", frame_rate);
            if (result >= 0) result += offset;
        }
    } else {
        const AVChannelLayout *layout = frame->ch_layout.nb_channels > 0
                                            ? &frame->ch_layout
                                            : &branch->decoder->ch_layout;
        int sample_rate = frame->sample_rate > 0 ? frame->sample_rate
                                                 : branch->decoder->sample_rate;
        const char *input_sample_format =
            av_get_sample_fmt_name((enum AVSampleFormat)frame->format);
        const char *output_sample_format =
            av_get_sample_fmt_name(branch->encoder->sample_fmt);
        source_name = "abuffer";
        sink_name = "abuffersink";
        source_filter = avfilter_get_by_name(source_name);
        sink_filter = avfilter_get_by_name(sink_name);
        if (sample_rate <= 0 || !input_sample_format || !output_sample_format ||
            av_channel_layout_describe(layout, layout_name, sizeof(layout_name)) < 0) {
            pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, node_id,
                               "cannot describe audio filter input");
            goto fail;
        }
        result = snprintf(source_args, sizeof(source_args),
                          "time_base=%d/%d:sample_rate=%d:sample_fmt=%s:"
                          "channel_layout=%s",
                          time_base.num, time_base.den, sample_rate, input_sample_format,
                          layout_name);
        if (result < 0 || (size_t)result >= sizeof(source_args)) {
            pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, node_id,
                               "audio filter input description is too long");
            goto fail;
        }
        if (av_channel_layout_describe(&branch->encoder->ch_layout, layout_name,
                                       sizeof(layout_name)) < 0) {
            pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, node_id,
                               "cannot describe encoder channel layout");
            goto fail;
        }
        result = snprintf(
            filter_description, sizeof(filter_description),
            "%s,aformat=sample_fmts=%s:sample_rates=%d:channel_layouts=%s",
            user_filters && user_filters[0] ? user_filters : "anull",
            output_sample_format, branch->encoder->sample_rate, layout_name);
    }
    if (result < 0 || (size_t)result >= sizeof(filter_description)) {
        pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, node_id,
                           "filter description exceeds the runtime limit");
        goto fail;
    }
    if (!source_filter || !sink_filter) {
        pipeline_error_set(error, TURBO_PIPELINE_EFFMPEG, node_id,
                           "required FFmpeg buffer filters are unavailable");
        goto fail;
    }
    result = avfilter_graph_create_filter(&branch->filter_source, source_filter, "in",
                                          source_args, NULL, branch->filter_graph);
    if (result < 0) {
        pipeline_ffmpeg_error(error, node_id, "create filter source", result);
        goto fail;
    }
    if (pipeline->compositor && branch->media_type == AVMEDIA_TYPE_VIDEO) {
        AVBufferSrcParameters *parameters = av_buffersrc_parameters_alloc();
        if (!parameters) {
            pipeline_error_set(error, TURBO_PIPELINE_ENOMEM, node_id,
                               "cannot allocate video filter color parameters");
            goto fail;
        }
        parameters->color_space = frame->colorspace;
        parameters->color_range = frame->color_range;
        result = av_buffersrc_parameters_set(branch->filter_source, parameters);
        av_free(parameters);
        if (result < 0) {
            pipeline_ffmpeg_error(error, node_id, "configure filter color parameters", result);
            goto fail;
        }
    }
    result = avfilter_graph_create_filter(&branch->filter_sink, sink_filter, "out", NULL,
                                          NULL, branch->filter_graph);
    if (result < 0) {
        pipeline_ffmpeg_error(error, node_id, "create filter sink", result);
        goto fail;
    }

    outputs = avfilter_inout_alloc();
    inputs = avfilter_inout_alloc();
    if (!outputs || !inputs) {
        pipeline_error_set(error, TURBO_PIPELINE_ENOMEM, node_id,
                           "cannot allocate filter endpoints");
        goto fail;
    }
    outputs->name = av_strdup("in");
    outputs->filter_ctx = branch->filter_source;
    outputs->pad_idx = 0;
    inputs->name = av_strdup("out");
    inputs->filter_ctx = branch->filter_sink;
    inputs->pad_idx = 0;
    if (!outputs->name || !inputs->name) {
        pipeline_error_set(error, TURBO_PIPELINE_ENOMEM, node_id,
                           "cannot allocate filter endpoint names");
        goto fail;
    }
    result = avfilter_graph_parse_ptr(branch->filter_graph, filter_description, &inputs,
                                      &outputs, NULL);
    if (result < 0) {
        pipeline_ffmpeg_error(error, node_id, "parse filter chain", result);
        goto fail;
    }
    result = avfilter_graph_config(branch->filter_graph, NULL);
    if (result < 0) {
        pipeline_ffmpeg_error(error, node_id, "configure filter graph", result);
        goto fail;
    }
    branch->filter_time_base = av_buffersink_get_time_base(branch->filter_sink);
    if (branch->media_type == AVMEDIA_TYPE_AUDIO && branch->encoder->frame_size > 0)
        av_buffersink_set_frame_size(branch->filter_sink,
                                     (unsigned)branch->encoder->frame_size);
    avfilter_inout_free(&inputs);
    avfilter_inout_free(&outputs);
    return 1;

fail:
    avfilter_inout_free(&inputs);
    avfilter_inout_free(&outputs);
    avfilter_graph_free(&branch->filter_graph);
    branch->filter_source = NULL;
    branch->filter_sink = NULL;
    return 0;
}

static AVStream *pipeline_output_stream(const pipeline_output_t *output,
                                        enum AVMediaType media_type) {
    return media_type == AVMEDIA_TYPE_AUDIO ? output->audio_stream
                                            : output->video_stream;
}

static int pipeline_write_packet_to_outputs(turbo_pipeline_t *pipeline,
                                            pipeline_branch_t *branch,
                                            const AVPacket *packet,
                                            AVRational source_time_base,
                                            const char *operation,
                                            turbo_pipeline_error_t *error) {
    size_t output_index;
    int packet_size = packet->size;
    for (output_index = 0; output_index < pipeline->output_count;
         ++output_index) {
        pipeline_output_t *output = &pipeline->outputs[output_index];
        AVStream *stream = pipeline_output_stream(output, branch->media_type);
        int result;
        if (!stream) {
            pipeline_error_set(error, TURBO_PIPELINE_ESTATE,
                               pipeline->nodes[output->mux_node].id,
                               "prepared output has no %s stream",
                               av_get_media_type_string(branch->media_type));
            return 0;
        }
        av_packet_unref(pipeline->output_packet);
        result = av_packet_ref(pipeline->output_packet, packet);
        if (result < 0) {
            pipeline_ffmpeg_error(error,
                                  pipeline->nodes[output->sink_node].id,
                                  "reference output packet", result);
            return 0;
        }
        av_packet_rescale_ts(pipeline->output_packet, source_time_base,
                             stream->time_base);
        pipeline->output_packet->stream_index = stream->index;
        pipeline->output_packet->pos = -1;
        pipeline_set_deadline(pipeline, pipeline->io_timeout_ms);
        result = av_interleaved_write_frame(output->format,
                                            pipeline->output_packet);
        pipeline_clear_deadline(pipeline);
        av_packet_unref(pipeline->output_packet);
        if (result < 0) {
            pipeline_ffmpeg_error(error,
                                  pipeline->nodes[output->sink_node].id,
                                  operation, result);
            return 0;
        }
        atomic_fetch_add_explicit(&pipeline->packets_written, 1,
                                  memory_order_relaxed);
        atomic_fetch_add_explicit(&pipeline->bytes_written,
                                  (unsigned long long)packet_size,
                                  memory_order_relaxed);
    }
    return 1;
}

static int pipeline_receive_encoded(turbo_pipeline_t *pipeline,
                                    pipeline_branch_t *branch,
                                    turbo_pipeline_error_t *error) {
    const char *node_id = pipeline->nodes[branch->encoder_node].id;
    for (;;) {
        int result = avcodec_receive_packet(branch->encoder, branch->encoded_packet);
        int packet_size;
        if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) return 1;
        if (result < 0) {
            pipeline_ffmpeg_error(error, node_id, "receive encoded packet", result);
            return 0;
        }
        if (branch->media_type == AVMEDIA_TYPE_VIDEO &&
            branch->encoded_packet->duration <= 0) {
            int frame_rate = pipeline->nodes[branch->encoder_node].config.frame_rate;
            if (frame_rate > 0)
                branch->encoded_packet->duration =
                    av_rescale_q(1, (AVRational){1, frame_rate}, branch->encoder->time_base);
        }
        if (pipeline->execution_mode == PIPELINE_EXECUTION_RUNTIME_RTP) {
            pipeline_runtime_track_t *track = branch->runtime_track;
            int64_t rtp_timestamp;
            packet_size = branch->encoded_packet->size;
            if (!track || !track->encoder ||
                branch->encoded_packet->pts == AV_NOPTS_VALUE) {
                av_packet_unref(branch->encoded_packet);
                pipeline_error_set(
                    error, TURBO_PIPELINE_ESTATE,
                    pipeline->nodes[pipeline->mux_node].id,
                    "Runtime encoded packet has no RTP track or presentation timestamp");
                return 0;
            }
            rtp_timestamp = av_rescale_q(
                branch->encoded_packet->pts, branch->encoder->time_base,
                (AVRational){1, track->output_info.clock_rate});
            result = rtp_payload_encode_input(
                track->encoder, branch->encoded_packet->data,
                branch->encoded_packet->size, (uint32_t)rtp_timestamp);
            av_packet_unref(branch->encoded_packet);
            if (result != 0) {
                pipeline_error_set(
                    error, TURBO_PIPELINE_EIO,
                    pipeline->nodes[pipeline->mux_node].id,
                    "RTP packetization failed for encoded %s packet (%d bytes)",
                    av_get_media_type_string(branch->media_type), packet_size);
                return 0;
            }
            continue;
        }
        result = pipeline_write_packet_to_outputs(
            pipeline, branch, branch->encoded_packet, branch->encoder->time_base,
            "write encoded packet", error);
        av_packet_unref(branch->encoded_packet);
        if (!result) return 0;
    }
}

static int pipeline_edit_video_frame(turbo_pipeline_t *pipeline,
                                     pipeline_branch_t *branch, AVFrame *frame,
                                     turbo_pipeline_error_t *error) {
    const char *node_id = pipeline->nodes[branch->encoder_node].id;
    turbo_pipeline_video_frame_t view;
    size_t i;
    int result;
    if (frame->format != AV_PIX_FMT_YUV420P ||
        frame->width <= 0 || frame->height <= 0) {
        pipeline_error_set(error, TURBO_PIPELINE_EFFMPEG, node_id,
                           "video editor received an invalid YUV420P frame");
        return 0;
    }
    if (pipeline->compositor &&
        (frame->colorspace != AVCOL_SPC_BT709 || frame->color_range != AVCOL_RANGE_MPEG ||
         frame->color_primaries != AVCOL_PRI_BT709 || frame->color_trc != AVCOL_TRC_BT709)) {
        pipeline_error_set(error, TURBO_PIPELINE_ECONFIG, node_id,
                           "compositor canvas requires limited-range BT.709");
        return 0;
    }
    result = av_frame_make_writable(frame);
    if (result < 0) {
        pipeline_ffmpeg_error(error, node_id, "make video frame writable", result);
        return 0;
    }
    view.width = frame->width;
    view.height = frame->height;
    view.pts = frame->pts;
    view.time_base_num = branch->encoder->time_base.num;
    view.time_base_den = branch->encoder->time_base.den;
    for (i = 0; i < sizeof(view.planes) / sizeof(view.planes[0]); ++i) {
        turbo_pipeline_video_plane_t *plane = &view.planes[i];
        int64_t stride = frame->linesize[i];
        uint64_t magnitude = (uint64_t)(stride < 0 ? -stride : stride);
        plane->row_bytes = (size_t)view.width;
        plane->rows = (size_t)view.height;
        if (i > 0) {
            plane->row_bytes = (plane->row_bytes + 1u) / 2u;
            plane->rows = (plane->rows + 1u) / 2u;
        }
        if (!frame->data[i] || magnitude < plane->row_bytes ||
            (plane->rows - 1u) * magnitude + plane->row_bytes > (uint64_t)PTRDIFF_MAX) {
            pipeline_error_set(error, TURBO_PIPELINE_EFFMPEG, node_id,
                               "invalid YUV420P plane %zu for video editing", i);
            return 0;
        }
        plane->data = frame->data[i];
        plane->stride = (ptrdiff_t)stride;
    }
    result = pipeline->video_editor(&view, pipeline->video_editor_context);
    if (result != 0) {
        pipeline_error_set(error, TURBO_PIPELINE_ECALLBACK, node_id,
                           "video frame editor returned %d", result);
        return 0;
    }
    return 1;
}

static int pipeline_send_encoded_frame(turbo_pipeline_t *pipeline,
                                       pipeline_branch_t *branch, AVFrame *frame,
                                       turbo_pipeline_error_t *error) {
    int result;
    if (frame && branch->media_type == AVMEDIA_TYPE_VIDEO && pipeline->video_editor &&
        !pipeline_edit_video_frame(pipeline, branch, frame, error))
        return 0;
    for (;;) {
        result = avcodec_send_frame(branch->encoder, frame);
        if (result != AVERROR(EAGAIN)) break;
        if (!pipeline_receive_encoded(pipeline, branch, error)) return 0;
    }
    if (result < 0 && result != AVERROR_EOF) {
        pipeline_ffmpeg_error(error, pipeline->nodes[branch->encoder_node].id,
                              frame ? "send frame to encoder" : "drain encoder", result);
        return 0;
    }
    if (frame)
        atomic_fetch_add_explicit(&pipeline->frames_encoded, 1, memory_order_relaxed);
    return pipeline_receive_encoded(pipeline, branch, error);
}

static int pipeline_receive_filtered(turbo_pipeline_t *pipeline,
                                     pipeline_branch_t *branch,
                                     turbo_pipeline_error_t *error) {
    const char *node_id = branch->filter_node >= 0
                              ? pipeline->nodes[branch->filter_node].id
                              : pipeline->nodes[branch->encoder_node].id;
    for (;;) {
        int result;
        if (atomic_load_explicit(&pipeline->stop_requested, memory_order_acquire)) return 1;
        result = av_buffersink_get_frame(branch->filter_sink, branch->filtered_frame);
        if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) return 1;
        if (result < 0) {
            pipeline_ffmpeg_error(error, node_id, "receive filtered frame", result);
            return 0;
        }
        if (branch->filtered_frame->pts != AV_NOPTS_VALUE)
            branch->filtered_frame->pts =
                av_rescale_q(branch->filtered_frame->pts, branch->filter_time_base,
                             branch->encoder->time_base);
        if (branch->filtered_frame->duration > 0)
            branch->filtered_frame->duration =
                av_rescale_q(branch->filtered_frame->duration, branch->filter_time_base,
                             branch->encoder->time_base);
        if (!pipeline_send_encoded_frame(pipeline, branch, branch->filtered_frame, error)) {
            av_frame_unref(branch->filtered_frame);
            return 0;
        }
        av_frame_unref(branch->filtered_frame);
    }
}

static int pipeline_compositor_input_color(turbo_pipeline_t *pipeline, AVFrame *frame) {
    turbo_compositor_input_color_t hint = pipeline_compositor_main_color(pipeline->compositor);
    if (hint != TURBO_COMPOSITOR_COLOR_FROM_FRAME) {
        int hd = hint == TURBO_COMPOSITOR_COLOR_BT709_LIMITED;
        enum AVColorSpace matrix = hd ? AVCOL_SPC_BT709 : AVCOL_SPC_SMPTE170M;
        enum AVColorPrimaries primaries = hd ? AVCOL_PRI_BT709 : AVCOL_PRI_SMPTE170M;
        enum AVColorTransferCharacteristic transfer = hd ? AVCOL_TRC_BT709 : AVCOL_TRC_SMPTE170M;
        if (frame->colorspace == AVCOL_SPC_UNSPECIFIED) frame->colorspace = matrix;
        if (frame->color_primaries == AVCOL_PRI_UNSPECIFIED) frame->color_primaries = primaries;
        if (frame->color_trc == AVCOL_TRC_UNSPECIFIED) frame->color_trc = transfer;
        if (frame->color_range == AVCOL_RANGE_UNSPECIFIED) frame->color_range = AVCOL_RANGE_MPEG;
        return frame->colorspace == matrix && frame->color_primaries == primaries &&
               frame->color_trc == transfer && frame->color_range == AVCOL_RANGE_MPEG;
    }
    return (frame->color_range == AVCOL_RANGE_MPEG || frame->color_range == AVCOL_RANGE_JPEG) &&
           (frame->colorspace == AVCOL_SPC_BT709 || frame->colorspace == AVCOL_SPC_SMPTE170M) &&
           (frame->color_primaries == AVCOL_PRI_BT709 || frame->color_primaries == AVCOL_PRI_SMPTE170M) &&
           (frame->color_trc == AVCOL_TRC_BT709 || frame->color_trc == AVCOL_TRC_SMPTE170M);
}

static int pipeline_process_decoded_frame(turbo_pipeline_t *pipeline,
                                          pipeline_branch_t *branch,
                                          turbo_pipeline_error_t *error) {
    int result;
    if (branch->decoded_frame->best_effort_timestamp != AV_NOPTS_VALUE)
        branch->decoded_frame->pts = branch->decoded_frame->best_effort_timestamp;
    if (pipeline->compositor && branch->media_type == AVMEDIA_TYPE_VIDEO &&
        !pipeline_compositor_input_color(pipeline, branch->decoded_frame)) {
        pipeline_error_set(error, TURBO_PIPELINE_ECONFIG,
                           pipeline->nodes[branch->decoder_node].id,
                           "compositor input requires matching SDR BT.709 or BT.601 color metadata");
        return 0;
    }
    if (!branch->encoder &&
        !pipeline_open_encoder(pipeline, branch, branch->decoded_frame, error))
        return 0;
    if (!pipeline_filter_init(pipeline, branch, branch->decoded_frame, error)) return 0;
    atomic_fetch_add_explicit(&pipeline->frames_decoded, 1, memory_order_relaxed);
    result = av_buffersrc_add_frame_flags(branch->filter_source, branch->decoded_frame,
                                          AV_BUFFERSRC_FLAG_KEEP_REF);
    av_frame_unref(branch->decoded_frame);
    if (result < 0) {
        pipeline_ffmpeg_error(error,
                              branch->filter_node >= 0
                                  ? pipeline->nodes[branch->filter_node].id
                                  : pipeline->nodes[branch->encoder_node].id,
                              "send frame to filter", result);
        return 0;
    }
    return pipeline_receive_filtered(pipeline, branch, error);
}

static int pipeline_receive_decoded(turbo_pipeline_t *pipeline,
                                    pipeline_branch_t *branch,
                                    turbo_pipeline_error_t *error) {
    for (;;) {
        int result = avcodec_receive_frame(branch->decoder, branch->decoded_frame);
        if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) return 1;
        if (result < 0) {
            pipeline_ffmpeg_error(error, pipeline->nodes[branch->decoder_node].id,
                                  "receive decoded frame", result);
            return 0;
        }
        if (!pipeline_process_decoded_frame(pipeline, branch, error)) return 0;
    }
}

static int pipeline_transcode_packet(turbo_pipeline_t *pipeline,
                                     pipeline_branch_t *branch, const AVPacket *packet,
                                     turbo_pipeline_error_t *error) {
    int result;
    for (;;) {
        result = avcodec_send_packet(branch->decoder, packet);
        if (result != AVERROR(EAGAIN)) break;
        if (!pipeline_receive_decoded(pipeline, branch, error)) return 0;
    }
    if (result < 0) {
        pipeline_ffmpeg_error(error, pipeline->nodes[branch->decoder_node].id,
                              "send packet to decoder", result);
        return 0;
    }
    return pipeline_receive_decoded(pipeline, branch, error);
}

static int pipeline_copy_packet(turbo_pipeline_t *pipeline, pipeline_branch_t *branch,
                                const AVPacket *packet,
                                turbo_pipeline_error_t *error) {
    return pipeline_write_packet_to_outputs(
        pipeline, branch, packet, branch->input_stream->time_base,
        "write copied packet", error);
}

static int pipeline_drain_branch(turbo_pipeline_t *pipeline, pipeline_branch_t *branch,
                                 turbo_pipeline_error_t *error) {
    int result;
    if (!branch->configured || branch->copy) return 1;
    result = avcodec_send_packet(branch->decoder, NULL);
    if (result < 0 && result != AVERROR_EOF) {
        pipeline_ffmpeg_error(error, pipeline->nodes[branch->decoder_node].id,
                              "drain decoder", result);
        return 0;
    }
    if (!pipeline_receive_decoded(pipeline, branch, error)) return 0;
    if (branch->filter_graph) {
        result = av_buffersrc_add_frame_flags(branch->filter_source, NULL, 0);
        if (result < 0 && result != AVERROR_EOF) {
            pipeline_ffmpeg_error(
                error,
                branch->filter_node >= 0 ? pipeline->nodes[branch->filter_node].id
                                         : pipeline->nodes[branch->encoder_node].id,
                "drain filter", result);
            return 0;
        }
        if (!pipeline_receive_filtered(pipeline, branch, error)) return 0;
    }
    return pipeline_send_encoded_frame(pipeline, branch, NULL, error);
}

static turbo_pipeline_status_t pipeline_write_header(turbo_pipeline_t *pipeline,
                                                     turbo_pipeline_error_t *error) {
    size_t output_index;
    for (output_index = 0; output_index < pipeline->output_count;
         ++output_index) {
        pipeline_output_t *output = &pipeline->outputs[output_index];
        turbo_pipeline_status_t status;
        int result;
        pipeline_set_deadline(pipeline, pipeline->open_timeout_ms);
        result = avformat_write_header(output->format, &output->options);
        pipeline_clear_deadline(pipeline);
        if (result < 0)
            return pipeline_ffmpeg_error(
                error, pipeline->nodes[output->mux_node].id,
                "write output header", result);
        output->header_written = 1;
        status = pipeline_reject_unused_option(
            output->options, pipeline->nodes[output->mux_node].id,
            "output header", error);
        if (status != TURBO_PIPELINE_OK) return status;
    }
    return TURBO_PIPELINE_OK;
}

static turbo_pipeline_status_t pipeline_write_trailer(turbo_pipeline_t *pipeline,
                                                      turbo_pipeline_error_t *error) {
    turbo_pipeline_status_t status = TURBO_PIPELINE_OK;
    size_t output_index;
    for (output_index = 0; output_index < pipeline->output_count;
         ++output_index) {
        pipeline_output_t *output = &pipeline->outputs[output_index];
        int result;
        if (!output->header_written) continue;
        pipeline_set_deadline(pipeline, pipeline->io_timeout_ms);
        result = av_write_trailer(output->format);
        pipeline_clear_deadline(pipeline);
        output->header_written = 0;
        if (result < 0 && status == TURBO_PIPELINE_OK)
            status = pipeline_ffmpeg_error(
                error, pipeline->nodes[output->mux_node].id,
                "write output trailer", result);
    }
    return status;
}

static turbo_pipeline_status_t pipeline_run_runtime_rtp(
    turbo_pipeline_t *pipeline, turbo_pipeline_error_t *error) {
    pipeline_runtime_rtp_t *runtime = &pipeline->runtime_rtp;
    turbo_pipeline_status_t status = TURBO_PIPELINE_OK;
    int stopped = 0;
    for (;;) {
        turbo_media_frame_t frame;
        int rc;
        sync_mutex_lock(&runtime->mutex);
        while (runtime->count == 0 &&
               !atomic_load_explicit(&pipeline->stop_requested,
                                     memory_order_acquire) &&
               atomic_load_explicit(&runtime->async_status,
                                    memory_order_acquire) ==
                   TURBO_PIPELINE_OK)
            sync_cond_wait(&runtime->available, &runtime->mutex);
        status = (turbo_pipeline_status_t)atomic_load_explicit(
            &runtime->async_status, memory_order_acquire);
        if (status != TURBO_PIPELINE_OK) {
            sync_mutex_unlock(&runtime->mutex);
            break;
        }
        if (atomic_load_explicit(&pipeline->stop_requested,
                                 memory_order_acquire)) {
            stopped = 1;
            sync_mutex_unlock(&runtime->mutex);
            break;
        }
        frame = runtime->entries[runtime->head].frame;
        sync_mutex_unlock(&runtime->mutex);

        rc = pipeline_runtime_process_packet(pipeline, &frame, error);

        sync_mutex_lock(&runtime->mutex);
        runtime->head = (runtime->head + 1u) % runtime->queue_capacity;
        runtime->count--;
        sync_mutex_unlock(&runtime->mutex);
        atomic_fetch_add_explicit(&pipeline->packets_read, 1,
                                  memory_order_relaxed);
        atomic_fetch_add_explicit(&pipeline->bytes_read,
                                  (unsigned long long)frame.size,
                                  memory_order_relaxed);
        if (rc != TURBO_MEDIA_OK) {
            status = error && error->code != TURBO_PIPELINE_OK
                         ? error->code
                         : TURBO_PIPELINE_EIO;
            break;
        }
    }
    /* All exits settle both Runtime sessions before publishing terminal
     * pipeline state. Downstream observes source end even when this runner
     * failed; its original processing/delivery error remains the run result.
     * Do not propagate an upstream error as a subscriber's enqueue failure. */
    pipeline_runtime_retire(runtime);
    if (status == TURBO_PIPELINE_ESOURCEENDED) {
        atomic_store_explicit(&pipeline->stop_requested, 0, memory_order_release);
        atomic_store_explicit(&pipeline->state, TURBO_PIPELINE_STATE_STOPPED,
                              memory_order_release);
        return pipeline_error_set(error, status, pipeline->nodes[pipeline->source_node].id,
                                  "Runtime input source generation ended");
    }
    if (stopped) {
        atomic_store_explicit(&pipeline->stop_requested, 0,
                              memory_order_release);
        atomic_store_explicit(&pipeline->state, TURBO_PIPELINE_STATE_STOPPED,
                              memory_order_release);
        return pipeline_error_set(error, TURBO_PIPELINE_ESTOPPED, NULL,
                                  "pipeline stopped by request");
    }
    if (status == TURBO_PIPELINE_EBACKPRESSURE) {
        atomic_store_explicit(&pipeline->state, TURBO_PIPELINE_STATE_FAILED,
                              memory_order_release);
        return pipeline_error_set(
            error, status, pipeline->nodes[pipeline->source_node].id,
            "Runtime RTP input queue is full or a packet exceeds max_packet_bytes");
    }
    atomic_store_explicit(&pipeline->state, TURBO_PIPELINE_STATE_FAILED,
                          memory_order_release);
    if (error && error->code != TURBO_PIPELINE_OK) return status;
    return pipeline_error_set(
        error, status == TURBO_PIPELINE_OK ? TURBO_PIPELINE_EIO : status,
        pipeline->nodes[pipeline->demux_node].id,
        "Runtime RTP depacketize/packetize or sink publish failed");
}

turbo_pipeline_status_t turbo_pipeline_run(turbo_pipeline_t *pipeline,
                                           turbo_pipeline_error_t *error) {
    turbo_pipeline_error_t local_error;
    turbo_pipeline_status_t status;
    int stopped = 0;
    int result;
    if (!error && pipeline && pipeline->video_editor) error = &local_error;
    pipeline_error_clear(error);
    if (!pipeline)
        return pipeline_error_set(error, TURBO_PIPELINE_EINVAL, NULL,
                                  "pipeline is required");
    if (atomic_load_explicit(&pipeline->state, memory_order_acquire) !=
        TURBO_PIPELINE_STATE_PREPARED)
        return pipeline_error_set(error, TURBO_PIPELINE_ESTATE, NULL,
                                  "run requires PREPARED state");
    atomic_store_explicit(&pipeline->state, TURBO_PIPELINE_STATE_RUNNING,
                          memory_order_release);
    /* Runtime/RTP uses the same terminal path even when stop was requested
     * before run. An already published async terminal retains precedence. */
    if (pipeline->execution_mode == PIPELINE_EXECUTION_RUNTIME_RTP)
        return pipeline_run_runtime_rtp(pipeline, error);
    if (atomic_load_explicit(&pipeline->stop_requested, memory_order_acquire)) {
        pipeline_release_runtime(pipeline);
        atomic_store_explicit(&pipeline->state, TURBO_PIPELINE_STATE_STOPPED,
                              memory_order_release);
        return pipeline_error_set(error, TURBO_PIPELINE_ESTOPPED, NULL,
                                  "pipeline stopped by request");
    }
    status = pipeline_write_header(pipeline, error);
    if (status != TURBO_PIPELINE_OK) goto fail;

    for (;;) {
        pipeline_branch_t *branch = NULL;
        if (atomic_load_explicit(&pipeline->stop_requested, memory_order_acquire)) {
            stopped = 1;
            break;
        }
        pipeline_set_deadline(pipeline, pipeline->io_timeout_ms);
        result = av_read_frame(pipeline->input, pipeline->input_packet);
        pipeline_clear_deadline(pipeline);
        if (result == AVERROR_EOF) {
            if (atomic_load_explicit(&pipeline->stop_requested,
                                     memory_order_acquire))
                stopped = 1;
            break;
        }
        if (result < 0) {
            if (atomic_load_explicit(&pipeline->stop_requested,
                                     memory_order_acquire)) {
                stopped = 1;
                break;
            }
            status = pipeline_ffmpeg_error(error,
                                           pipeline->nodes[pipeline->source_node].id,
                                           "read input packet", result);
            goto fail;
        }
        atomic_fetch_add_explicit(&pipeline->packets_read, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&pipeline->bytes_read,
                                  (unsigned long long)pipeline->input_packet->size,
                                  memory_order_relaxed);
        if (pipeline->audio.configured &&
            pipeline->input_packet->stream_index == pipeline->audio.input_stream_index)
            branch = &pipeline->audio;
        else if (pipeline->video.configured &&
                 pipeline->input_packet->stream_index == pipeline->video.input_stream_index)
            branch = &pipeline->video;

        if (branch) {
            int ok = branch->copy
                         ? pipeline_copy_packet(pipeline, branch,
                                                pipeline->input_packet, error)
                         : pipeline_transcode_packet(pipeline, branch,
                                                     pipeline->input_packet, error);
            av_packet_unref(pipeline->input_packet);
            if (!ok) {
                status = error ? error->code : TURBO_PIPELINE_EFFMPEG;
                goto fail;
            }
        } else {
            av_packet_unref(pipeline->input_packet);
        }
    }

    if (atomic_load_explicit(&pipeline->stop_requested, memory_order_acquire) ||
        atomic_load_explicit(&pipeline->state, memory_order_acquire) ==
            TURBO_PIPELINE_STATE_STOPPING)
        stopped = 1;
    if (!stopped &&
        (!pipeline_drain_branch(pipeline, &pipeline->audio, error) ||
         !pipeline_drain_branch(pipeline, &pipeline->video, error))) {
        status = error ? error->code : TURBO_PIPELINE_EFFMPEG;
        goto fail;
    }
    if (stopped)
        atomic_store_explicit(&pipeline->stop_requested, 0, memory_order_release);
    status = pipeline_write_trailer(pipeline, error);
    if (status != TURBO_PIPELINE_OK) goto fail;
    pipeline_release_runtime(pipeline);
    atomic_store_explicit(&pipeline->state, TURBO_PIPELINE_STATE_STOPPED,
                          memory_order_release);
    if (stopped)
        return pipeline_error_set(error, TURBO_PIPELINE_ESTOPPED, NULL,
                                  "pipeline stopped by request");
    return TURBO_PIPELINE_OK;

fail:
    av_packet_unref(pipeline->input_packet);
    pipeline_release_runtime(pipeline);
    if (atomic_load_explicit(&pipeline->stop_requested, memory_order_acquire)) {
        atomic_store_explicit(&pipeline->state, TURBO_PIPELINE_STATE_STOPPED,
                              memory_order_release);
        return pipeline_error_set(error, TURBO_PIPELINE_ESTOPPED, NULL,
                                  "pipeline stopped by request");
    }
    atomic_store_explicit(&pipeline->state, TURBO_PIPELINE_STATE_FAILED,
                          memory_order_release);
    return status;
}

turbo_pipeline_status_t turbo_pipeline_request_stop(turbo_pipeline_t *pipeline) {
    int state;
    int expected;
    if (!pipeline) return TURBO_PIPELINE_EINVAL;
    state = atomic_load_explicit(&pipeline->state, memory_order_acquire);
    if (state != TURBO_PIPELINE_STATE_PREPARED &&
        state != TURBO_PIPELINE_STATE_RUNNING &&
        state != TURBO_PIPELINE_STATE_STOPPING)
        return TURBO_PIPELINE_ESTATE;
    atomic_store_explicit(&pipeline->stop_requested, 1, memory_order_release);
    if (pipeline->execution_mode == PIPELINE_EXECUTION_RUNTIME_RTP)
        pipeline_runtime_seal(&pipeline->runtime_rtp);
    if (state == TURBO_PIPELINE_STATE_RUNNING) {
        expected = TURBO_PIPELINE_STATE_RUNNING;
        atomic_compare_exchange_strong_explicit(
            &pipeline->state, &expected, TURBO_PIPELINE_STATE_STOPPING,
            memory_order_acq_rel, memory_order_acquire);
    }
    return TURBO_PIPELINE_OK;
}

turbo_pipeline_state_t turbo_pipeline_state(const turbo_pipeline_t *pipeline) {
    if (!pipeline) return TURBO_PIPELINE_STATE_FAILED;
    return (turbo_pipeline_state_t)atomic_load_explicit(&pipeline->state,
                                                        memory_order_acquire);
}

turbo_pipeline_status_t turbo_pipeline_stats(const turbo_pipeline_t *pipeline,
                                             turbo_pipeline_stats_t *stats) {
    if (!pipeline || !stats) return TURBO_PIPELINE_EINVAL;
    stats->packets_read =
        atomic_load_explicit(&pipeline->packets_read, memory_order_relaxed);
    stats->packets_written =
        atomic_load_explicit(&pipeline->packets_written, memory_order_relaxed);
    stats->frames_decoded =
        atomic_load_explicit(&pipeline->frames_decoded, memory_order_relaxed);
    stats->frames_encoded =
        atomic_load_explicit(&pipeline->frames_encoded, memory_order_relaxed);
    stats->bytes_read =
        atomic_load_explicit(&pipeline->bytes_read, memory_order_relaxed);
    stats->bytes_written =
        atomic_load_explicit(&pipeline->bytes_written, memory_order_relaxed);
    return TURBO_PIPELINE_OK;
}

void turbo_pipeline_destroy(turbo_pipeline_t *pipeline) {
    int state;
    if (!pipeline) return;
    state = atomic_load_explicit(&pipeline->state, memory_order_acquire);
    if (state == TURBO_PIPELINE_STATE_RUNNING ||
        state == TURBO_PIPELINE_STATE_STOPPING) {
        turbo_pipeline_request_stop(pipeline);
        return;
    }
    pipeline_release_runtime(pipeline);
    if (pipeline->compositor) pipeline_compositor_unbind(pipeline->compositor);
    free(pipeline);
}
