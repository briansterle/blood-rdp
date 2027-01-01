/* Lazy SDL 3 audio recording stream for AUDIO_INPUT.
 * No global state: each rr_mic owns its stream, bounded ring buffer, mutex, and wake event type.
 * SDL_INIT_AUDIO is NOT called until rr_start is called when the server sends MSG_SNDIN_OPEN. */
#include <SDL3/SDL.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 120 ms ring at 48 kHz stereo s16le keeps latency low and drops stale audio if stalled. */
#define RM_MAX_RING_BYTES (48000u * 4u * 120u / 1000u)

typedef struct rr_mic {
    SDL_AudioStream *stream;
    SDL_Mutex *lock;
    uint32_t event_type;
    int initialized;
    uint32_t rate;
    uint16_t channels;
    size_t frame_bytes;
    size_t packet_bytes;
    size_t ring_cap;
    size_t head;
    size_t len;
    int signaled;
    uint8_t ring[RM_MAX_RING_BYTES];
} rr_mic;

static void push_mic_event(uint32_t event_type) {
    if (event_type == 0) return;
    SDL_Event e;
    SDL_zero(e);
    e.type = event_type;
    SDL_PushEvent(&e);
}

static void SDLCALL mic_cb(void *userdata, SDL_AudioStream *stream, int additional_amount, int total_amount) {
    (void)additional_amount;
    (void)total_amount;
    rr_mic *m = userdata;
    uint8_t tmp[4096];
    int notify = 0;

    for (;;) {
        int got = SDL_GetAudioStreamData(stream, tmp, (int)sizeof(tmp));
        if (got <= 0) break;
        size_t nbytes = (size_t)got;

        SDL_LockMutex(m->lock);
        size_t fb = m->frame_bytes ? m->frame_bytes : 2u;
        size_t cap = m->ring_cap ? m->ring_cap : RM_MAX_RING_BYTES;
        nbytes -= nbytes % fb;
        if (nbytes > 0) {
            const uint8_t *src = tmp;
            if (nbytes >= cap) {
                src += nbytes - cap;
                nbytes = cap;
                m->head = 0;
                m->len = 0;
            } else if (m->len + nbytes > cap) {
                size_t drop = m->len + nbytes - cap;
                drop -= drop % fb;
                if (drop < m->len + nbytes - cap) drop += fb;
                if (drop > m->len) drop = m->len;
                m->head = (m->head + drop) % cap;
                m->len -= drop;
            }
            size_t tail = (m->head + m->len) % cap;
            size_t first = cap - tail;
            if (first > nbytes) first = nbytes;
            memcpy(m->ring + tail, src, first);
            if (nbytes > first) memcpy(m->ring, src + first, nbytes - first);
            m->len += nbytes;
        }
        if (!m->signaled && m->len >= m->packet_bytes) {
            m->signaled = 1;
            notify = 1;
        }
        SDL_UnlockMutex(m->lock);
    }

    if (notify) push_mic_event(m->event_type);
}

rr_mic *rr_open(uint32_t event_type) {
    rr_mic *m = calloc(1, sizeof(*m));
    if (!m) return NULL;
    m->lock = SDL_CreateMutex();
    if (!m->lock) {
        free(m);
        return NULL;
    }
    m->event_type = event_type;
    return m;
}

void rr_stop(rr_mic *m) {
    if (!m) return;
    /* Destroy stream outside m->lock so an in-flight callback cannot deadlock. */
    if (m->stream) {
        SDL_DestroyAudioStream(m->stream);
        m->stream = NULL;
    }
    SDL_LockMutex(m->lock);
    m->head = 0;
    m->len = 0;
    m->signaled = 0;
    m->rate = 0;
    m->channels = 0;
    SDL_UnlockMutex(m->lock);
    if (m->initialized) {
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        m->initialized = 0;
    }
}

void rr_close(rr_mic *m) {
    if (!m) return;
    rr_stop(m);
    if (m->lock) SDL_DestroyMutex(m->lock);
    free(m);
}

int32_t rr_start(rr_mic *m, uint32_t rate, uint16_t channels, uint32_t packet_frames) {
    if (!m || (rate != 44100u && rate != 48000u) || (channels != 1u && channels != 2u)) return -1;
    if (m->stream && m->rate == rate && m->channels == channels) {
        size_t fb = (size_t)channels * 2u;
        size_t pf = packet_frames > 0 ? packet_frames : (rate / 100u);
        if (pf > rate / 50u) pf = rate / 50u;
        SDL_LockMutex(m->lock);
        m->packet_bytes = pf * fb;
        SDL_UnlockMutex(m->lock);
        return 0;
    }
    rr_stop(m);

    /* Use 256-frame capture callbacks (~5.8 ms at 44.1 kHz) so PipeWire delivers steady
     * chunks without underrunning the server's low-latency stream. */
    uint32_t dev_frames = rate == 48000u ? 480u : 441u;
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "256");

    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) return -1;
    m->initialized = 1;

    size_t fb = (size_t)channels * 2u;
    size_t pf = packet_frames > 0 ? packet_frames : dev_frames;
    if (pf > rate / 50u) pf = rate / 50u;
    size_t cap = (size_t)rate * fb * 120u / 1000u;
    cap -= cap % fb;
    if (cap > RM_MAX_RING_BYTES) cap = RM_MAX_RING_BYTES - (RM_MAX_RING_BYTES % fb);

    SDL_LockMutex(m->lock);
    m->rate = rate;
    m->channels = channels;
    m->frame_bytes = fb;
    m->packet_bytes = pf * fb;
    m->ring_cap = cap;
    m->head = 0;
    m->len = 0;
    m->signaled = 0;
    SDL_UnlockMutex(m->lock);

    SDL_AudioSpec spec;
    spec.format = SDL_AUDIO_S16LE;
    spec.channels = (int)channels;
    spec.freq = (int)rate;
    m->stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_RECORDING, &spec, mic_cb, m);
    if (!m->stream) {
        rr_stop(m);
        return -1;
    }
    SDL_ResumeAudioStreamDevice(m->stream);
    return 0;
}

uint64_t rr_read(rr_mic *m, uint8_t *out, size_t cap) {
    if (!m || !out || cap == 0) return 0;
    SDL_LockMutex(m->lock);
    size_t fb = m->frame_bytes ? m->frame_bytes : 2u;
    size_t ring_cap = m->ring_cap ? m->ring_cap : RM_MAX_RING_BYTES;
    size_t want = cap - (cap % fb);
    size_t take = m->len < want ? m->len : want;
    take -= take % fb;
    if (take > 0) {
        size_t first = ring_cap - m->head;
        if (first > take) first = take;
        memcpy(out, m->ring + m->head, first);
        if (take > first) memcpy(out + first, m->ring, take - first);
        m->head = (m->head + take) % ring_cap;
        m->len -= take;
    }
    if (m->len < m->packet_bytes) m->signaled = 0;
    SDL_UnlockMutex(m->lock);
    return (uint64_t)take;
}
