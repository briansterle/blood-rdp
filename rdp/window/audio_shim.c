/* Lazy SDL 3 audio playback stream for rdpsnd.
 * SDL_INIT_AUDIO is NOT called until the first non-empty wave arrives. */
#include <SDL3/SDL.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Silence played first, so that a wave that comes a little late leaves no gap. */
#define RA_HEAD_START_MS 40u
#define RA_TARGET_BUFFERED_MS 100u
#define RA_HARD_CAP_MS 200u
#define RA_RAMP_FRAMES 64u

typedef struct ra_audio {
    SDL_AudioStream *stream;
    int initialized;
    uint32_t rate;
    uint16_t channels;
    uint16_t vol_left;
    uint16_t vol_right;
    uint8_t *scratch;
    size_t scratch_cap;
    uint64_t dropped;
} ra_audio;

ra_audio *ra_open(void) {
    ra_audio *a = calloc(1, sizeof(*a));
    if (!a) return NULL;
    a->vol_left = 0xFFFFu;
    a->vol_right = 0xFFFFu;
    return a;
}

void ra_stream_close(ra_audio *a) {
    if (!a || !a->stream) return;
    SDL_ClearAudioStream(a->stream);
}

void ra_close(ra_audio *a) {
    if (!a) return;
    if (a->stream) {
        SDL_DestroyAudioStream(a->stream);
        a->stream = NULL;
    }
    if (a->initialized) {
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        a->initialized = 0;
    }
    free(a->scratch);
    free(a);
}

void ra_set_volume(ra_audio *a, uint16_t left, uint16_t right) {
    if (!a) return;
    a->vol_left = left;
    a->vol_right = right;
}

static int ensure_stream(ra_audio *a, uint32_t rate, uint16_t channels) {
    if (a->stream && a->rate == rate && a->channels == channels) return 1;
    if (a->stream) {
        SDL_DestroyAudioStream(a->stream);
        a->stream = NULL;
    }
    if (!a->initialized) {
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) return 0;
        a->initialized = 1;
    }
    SDL_AudioSpec spec;
    spec.format = SDL_AUDIO_S16LE;
    spec.channels = (int)channels;
    spec.freq = (int)rate;
    a->stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
    if (!a->stream) return 0;
    a->rate = rate;
    a->channels = channels;
    SDL_ResumeAudioStreamDevice(a->stream);
    return 1;
}

static uint8_t *ensure_scratch(ra_audio *a, size_t nbytes) {
    if (a->scratch_cap >= nbytes) return a->scratch;
    uint8_t *p = realloc(a->scratch, nbytes);
    if (!p) return NULL;
    a->scratch = p;
    a->scratch_cap = nbytes;
    return p;
}

/* Queues interleaved 16-bit LE PCM. Returns estimated queued latency in milliseconds. */
uint32_t ra_play(ra_audio *a, uint32_t rate, uint16_t channels, const uint8_t *pcm, size_t nbytes) {
    if (!a || !pcm || nbytes < 4 || rate == 0 || channels == 0 || channels > 2) return 0;
    if (!ensure_stream(a, rate, channels)) return 0;

    uint32_t frame_bytes = (uint32_t)channels * 2u;
    size_t usable = nbytes - (nbytes % frame_bytes);
    if (usable == 0) return 0;

    uint64_t bytes_per_sec = (uint64_t)rate * frame_bytes;
    int queued = SDL_GetAudioStreamQueued(a->stream);
    if (queued < 0) queued = 0;

    uint64_t target_bytes = (bytes_per_sec * RA_TARGET_BUFFERED_MS) / 1000u;
    uint64_t hard_bytes = (bytes_per_sec * RA_HARD_CAP_MS) / 1000u;

    /* Drop stale buffered audio if we fell badly behind, keeping delay low. */
    if ((uint64_t)queued > hard_bytes) {
        SDL_ClearAudioStream(a->stream);
        queued = 0;
        a->dropped++;
    } else if ((uint64_t)queued > target_bytes) {
        a->dropped++;
        return (uint32_t)(((uint64_t)queued * 1000u) / bytes_per_sec);
    }

    int need_ramp = (queued == 0);
    int need_vol = (a->vol_left != 0xFFFFu || a->vol_right != 0xFFFFu);
    const void *to_put = pcm;

    if (need_ramp || need_vol) {
        uint8_t *buf = ensure_scratch(a, usable);
        if (buf) {
            memcpy(buf, pcm, usable);
            int16_t *s = (int16_t *)buf;
            size_t frames = usable / frame_bytes;
            for (size_t i = 0; i < frames; i++) {
                uint32_t ramp = (need_ramp && i < RA_RAMP_FRAMES) ? (uint32_t)(i + 1) : RA_RAMP_FRAMES;
                int32_t l = s[i * channels];
                if (need_vol) l = (int32_t)(((int64_t)l * a->vol_left) / 65535);
                if (need_ramp && i < RA_RAMP_FRAMES) l = (int32_t)(((int64_t)l * ramp) / RA_RAMP_FRAMES);
                s[i * channels] = (int16_t)l;
                if (channels == 2) {
                    int32_t r = s[i * 2 + 1];
                    if (need_vol) r = (int32_t)(((int64_t)r * a->vol_right) / 65535);
                    if (need_ramp && i < RA_RAMP_FRAMES) r = (int32_t)(((int64_t)r * ramp) / RA_RAMP_FRAMES);
                    s[i * 2 + 1] = (int16_t)r;
                }
            }
            to_put = buf;
        }
    }

    if (queued == 0) {
        static const uint8_t silence[RA_HEAD_START_MS * 192u]; /* enough at 48 kHz in stereo */
        uint64_t head = bytes_per_sec * RA_HEAD_START_MS / 1000u;
        head -= head % frame_bytes;
        if (head <= sizeof silence) SDL_PutAudioStreamData(a->stream, silence, (int)head);
    }
    SDL_PutAudioStreamData(a->stream, to_put, (int)usable);
    int after = SDL_GetAudioStreamQueued(a->stream);
    if (after < 0) after = 0;
    return (uint32_t)(((uint64_t)after * 1000u) / bytes_per_sec);
}
