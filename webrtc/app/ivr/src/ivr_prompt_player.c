#include "ivr_prompt_player.h"
#include "ivr_prompt_text.h"
#ifdef IVR_WITH_LINNET
#include "ivr_linnet.h"
#endif
#include "ivr_thread.h"

#include <core/clock.h>
#include <core/fmt.h>
#include <file/fs.h>
#include <miniaudio.h>
#include <stdlib.h>
#include <string.h>

enum {
    IVR_PROMPT_MAX_ASSET_BYTES = 1024 * 1024,
    IVR_PROMPT_MAX_SAMPLE_RATE = 48000,
    IVR_PROMPT_MAX_ID_LENGTH = 63
};

struct ivr_prompt_player {
    ivr_prompt_player_config_t config;
    ivr_mutex_t lock;
    ivr_thread_t thread;
    ivr_atomic_int_t cancelled;
    ivr_atomic_int_t playing;
    int suspended;
    uint64_t operation_generation;
    size_t samples_per_frame;
    size_t frame_count;
    int16_t *pcm;
#ifdef IVR_WITH_LINNET
    char text[IVR_TEXT_MAX_BYTES + 1u];
    uint64_t deadline_ms;
#endif
};

static ivr_status_t decode_prompt(fs_root_file_t *file, uint32_t rate, size_t samples_per_frame,
                                   int16_t **out_pcm, size_t *out_frames) {
    fs_stat_t stat;
    if (fs_root_file_stat(file, &stat) != 0 || stat.size == 0 || stat.size > IVR_PROMPT_MAX_ASSET_BYTES) {
        return IVR_EINVAL;
    }
    size_t length = (size_t)stat.size;
    unsigned char *bytes = malloc(length);
    if (!bytes) return IVR_ENOSPC;
    size_t offset = 0;
    while (offset < length) {
        const int read = fs_root_file_read(file, (char *)bytes + offset, length - offset);
        if (read <= 0) {
            free(bytes);
            return IVR_ESTATE;
        }
        offset += (size_t)read;
    }

    ma_decoder_config config = ma_decoder_config_init(ma_format_s16, 1u, rate);
    config.encodingFormat = ma_encoding_format_wav;
    ma_decoder decoder;
    if (ma_decoder_init_memory(bytes, length, &config, &decoder) != MA_SUCCESS) {
        free(bytes);
        return IVR_EINVAL;
    }
    ma_uint64 samples = 0;
    ivr_status_t status = IVR_EINVAL;
    if (ma_decoder_get_length_in_pcm_frames(&decoder, &samples) == MA_SUCCESS &&
        samples > 0 && samples <= (ma_uint64)rate * IVR_PROMPT_MAX_SECONDS) {
        /* The clip and rate bounds also bound the final frame's zero padding. */
        const size_t frames = ((size_t)samples + samples_per_frame - 1u) / samples_per_frame;
        int16_t *pcm = calloc(frames * samples_per_frame, sizeof(*pcm));
        if (pcm) {
            ma_uint64 decoded = 0;
            const ma_result read = ma_decoder_read_pcm_frames(&decoder, pcm, samples, &decoded);
            if ((read == MA_SUCCESS || read == MA_AT_END) && decoded == samples) {
                *out_pcm = pcm;
                *out_frames = frames;
                status = IVR_OK;
            } else {
                free(pcm);
            }
        } else {
            status = IVR_ENOSPC;
        }
    }
    ma_decoder_uninit(&decoder);
    free(bytes);
    return status;
}

static ivr_status_t load_prompt(ivr_prompt_player_t *player, const ivr_bytes_view_t *resource) {
#ifdef IVR_WITH_LINNET
    player->text[0] = '\0';
    const size_t prefix_size = sizeof(IVR_TEXT_PREFIX) - 1u;
    if (resource->size >= prefix_size &&
        memcmp(resource->data, IVR_TEXT_PREFIX, prefix_size) == 0) {
        if (!player->config.tts) return IVR_ESTATE;
        const size_t length = resource->size - prefix_size;
        if (!ivr_prompt_text_valid(resource->data + prefix_size, length)) return IVR_EINVAL;
        memcpy(player->text, resource->data + prefix_size, length);
        player->text[length] = '\0';
        return IVR_OK;
    }
#endif
    static const char prefix[] = "prompt:";
    static const char allowed[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    if (resource->size < sizeof(prefix) || resource->size > sizeof(prefix) - 1u + IVR_PROMPT_MAX_ID_LENGTH ||
        memcmp(resource->data, prefix, sizeof(prefix) - 1u) != 0) return IVR_EINVAL;
    const char *id = resource->data + sizeof(prefix) - 1u;
    const size_t id_length = resource->size - (sizeof(prefix) - 1u);
    for (size_t i = 0; i < id_length; ++i) {
        if (!memchr(allowed, id[i], sizeof(allowed) - 1u)) return IVR_EINVAL;
    }
    char filename[IVR_PROMPT_MAX_ID_LENGTH + sizeof(".wav")];
    const int size = fmt(filename, sizeof(filename), "{}.wav", vstr_from_buf(id, id_length));
    if (size <= 0 || (size_t)size >= sizeof(filename)) return IVR_EINVAL;

    fs_root_t *root = NULL;
    if (fs_root_open(player->config.asset_directory, &root) != 0) return IVR_ESTATE;
    fs_root_file_t *file = NULL;
    ivr_status_t status = IVR_ENOTFOUND;
    if (fs_root_file_open(root, filename, SALTS_FS_O_RDONLY, 0, &file) == 0) {
        status = decode_prompt(file, player->config.sample_rate, player->samples_per_frame,
                                &player->pcm, &player->frame_count);
        fs_root_file_close(file);
    }
    fs_root_close(root);
    return status;
}

static void *play_prompt(void *context) {
    ivr_prompt_player_t *player = context;
    const ivr_prompt_player_config_t *config = &player->config;
    const size_t frame_bytes = player->samples_per_frame * sizeof(*player->pcm);
    size_t sent = 0;
    ivr_prompt_outcome_t outcome = IVR_PROMPT_FINISHED;
    uint64_t start_ms = 0;
#ifdef IVR_WITH_LINNET
    ivr_linnet_stream_t *stream = NULL;
    int16_t speech[IVR_PROMPT_MAX_SAMPLE_RATE * IVR_WHIP_AUDIO_FRAME_MS / 1000u];
    if (player->text[0] && !atomic_load(&player->cancelled)) {
        stream = ivr_linnet_open(config->tts, player->text, config->sample_rate);
        if (!stream) outcome = IVR_PROMPT_SYNTHESIS_FAILED;
    }
#endif
    while (outcome == IVR_PROMPT_FINISHED && !atomic_load(&player->cancelled)) {
        const uint8_t *frame;
#ifdef IVR_WITH_LINNET
        if (stream) {
            const int ready = ivr_linnet_read(stream, speech, player->samples_per_frame);
            if (ready < 0) outcome = IVR_PROMPT_SYNTHESIS_FAILED;
            if (ready <= 0) break;
            frame = (const uint8_t *)speech;
        } else
#endif
        {
            if (sent >= player->frame_count) break;
            frame = (const uint8_t *)(player->pcm + sent * player->samples_per_frame);
        }
        /* Prepare the next frame during the current playout interval. */
        const uint64_t now = monotonic_ms();
        if (!sent) start_ms = now;
        const uint64_t due = start_ms + sent * IVR_WHIP_AUDIO_FRAME_MS;
        if (now < due) ivr_thread_sleep_ms(due - now);
        if (atomic_load(&player->cancelled)) break;
#ifdef IVR_WITH_LINNET
        if (stream && player->deadline_ms && monotonic_ms() >= player->deadline_ms) {
            outcome = IVR_PROMPT_SYNTHESIS_FAILED;
            break;
        }
#endif
        if (config->transport.play_audio(config->transport.context, &config->call, frame, frame_bytes,
                                         config->sample_rate) != 0) {
            outcome = IVR_PROMPT_TRANSPORT_FAILED;
            break;
        }
        ++sent;
    }
    if (outcome == IVR_PROMPT_FINISHED && sent && !atomic_load(&player->cancelled)) {
        const uint64_t end_ms = start_ms + sent * IVR_WHIP_AUDIO_FRAME_MS;
        const uint64_t now = monotonic_ms();
        if (now < end_ms) ivr_thread_sleep_ms(end_ms - now);
    }
#ifdef IVR_WITH_LINNET
    if (stream && outcome == IVR_PROMPT_FINISHED && player->deadline_ms &&
        monotonic_ms() >= player->deadline_ms) outcome = IVR_PROMPT_SYNTHESIS_FAILED;
    ivr_linnet_close(stream);
#endif
    if (atomic_load(&player->cancelled)) outcome = IVR_PROMPT_CANCELLED;
    free(player->pcm);
    player->pcm = NULL;
    config->on_complete(config->context, &config->call, player->operation_generation, outcome, sent);
    atomic_store(&player->playing, 0);
    return NULL;
}

int ivr_prompt_sample_rate_valid(uint32_t sample_rate) {
    return sample_rate && sample_rate <= IVR_PROMPT_MAX_SAMPLE_RATE &&
           sample_rate * IVR_WHIP_AUDIO_FRAME_MS % 1000u == 0;
}

ivr_status_t ivr_prompt_player_create(const ivr_prompt_player_config_t *config,
                                      ivr_prompt_player_t **out) {
    if (!out) return IVR_EINVAL;
    *out = NULL;
    if (!config || !config->asset_directory || !config->asset_directory[0] ||
        !config->transport.play_audio || !config->on_complete ||
        !ivr_prompt_sample_rate_valid(config->sample_rate)) return IVR_EINVAL;
    ivr_prompt_player_t *player = calloc(1, sizeof(*player));
    if (!player) return IVR_ENOSPC;
    if (ivr_mutex_init(&player->lock) != 0) {
        free(player);
        return IVR_ENOSPC;
    }
    atomic_init(&player->cancelled, 0);
    atomic_init(&player->playing, 0);
    player->config = *config;
    player->suspended = 1;
    player->samples_per_frame = config->sample_rate * IVR_WHIP_AUDIO_FRAME_MS / 1000u;
    *out = player;
    return IVR_OK;
}

ivr_status_t ivr_prompt_player_start(ivr_prompt_player_t *player, uint64_t operation_generation,
                                     uint64_t deadline_ms, const ivr_bytes_view_t *resource) {
    if (!player || !operation_generation || !resource || !resource->data) return IVR_EINVAL;
    ivr_mutex_lock(&player->lock);
    if (player->suspended || atomic_load(&player->playing)) {
        const ivr_status_t status = player->suspended ? IVR_ESTATE : IVR_EBUSY;
        ivr_mutex_unlock(&player->lock);
        return status;
    }
    if (deadline_ms && monotonic_ms() > deadline_ms) {
        ivr_mutex_unlock(&player->lock);
        return IVR_ESTALE;
    }
    if (player->thread.handle) ivr_thread_join(&player->thread);
    ivr_status_t status = load_prompt(player, resource);
    if (status == IVR_OK) {
        if (deadline_ms && monotonic_ms() > deadline_ms) {
            status = IVR_ESTALE;
        } else {
            player->operation_generation = operation_generation;
#ifdef IVR_WITH_LINNET
            player->deadline_ms = deadline_ms;
#endif
            atomic_store(&player->cancelled, 0);
            atomic_store(&player->playing, 1);
            if (ivr_thread_create(&player->thread, play_prompt, player) != 0) {
                atomic_store(&player->playing, 0);
                status = IVR_ENOSPC;
            }
        }
        if (status != IVR_OK) {
            free(player->pcm);
            player->pcm = NULL;
        }
    }
    ivr_mutex_unlock(&player->lock);
    return status;
}

void ivr_prompt_player_suspend(ivr_prompt_player_t *player) {
    if (!player) return;
    ivr_mutex_lock(&player->lock);
    player->suspended = 1;
    atomic_store(&player->cancelled, 1);
    if (player->thread.handle) ivr_thread_join(&player->thread);
    ivr_mutex_unlock(&player->lock);
}

void ivr_prompt_player_resume(ivr_prompt_player_t *player) {
    if (!player) return;
    ivr_mutex_lock(&player->lock);
    player->suspended = 0;
    ivr_mutex_unlock(&player->lock);
}

void ivr_prompt_player_destroy(ivr_prompt_player_t *player) {
    if (!player) return;
    ivr_prompt_player_suspend(player);
    ivr_mutex_destroy(&player->lock);
    free(player);
}
