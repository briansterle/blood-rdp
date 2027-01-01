/* A microphone for the programs here that plays what a client records.
 *
 * It is a PipeWire node of its own. libpulse could only build one from a null sink, which is an output as well.
 * Where there is no sound card, that would take the place of the dummy output that all programs play to, and
 * the client would hear nothing any more. Such a sink would also outlive this process. */
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

/* How much sound has to wait before it is played, as it arrives unevenly, and how much may. */
enum { LEAST_MS = 20, MOST_MS = 60, MAX_RATE = 48000, MAX_FRAME = 4 };

typedef struct rmic {
    struct pw_thread_loop *loop;
    struct pw_stream *stream;
    int event;
    uint32_t rate, frame; /* frame: the bytes of one sample for all channels */
    atomic_int failed, recording;
    /* Under the lock of `loop`. */
    int is_flowing;
    size_t waiting;
    uint8_t sound[MAX_RATE / 1000 * MAX_FRAME * MOST_MS];
} rmic;

static size_t bytes_of(const rmic *m, uint32_t ms) { return (size_t)m->rate * ms / 1000 * m->frame; }

static void drop(rmic *m, size_t n) {
    m->waiting -= n;
    memmove(m->sound, m->sound + n, m->waiting);
}

static void on_state(void *user, enum pw_stream_state old, enum pw_stream_state state, const char *error) {
    (void)old;
    (void)error;
    rmic *m = user;
    if (state == PW_STREAM_STATE_ERROR || (state == PW_STREAM_STATE_UNCONNECTED && old != state)) atomic_store(&m->failed, 1);
    /* Nobody hears what was said before. */
    if (state == PW_STREAM_STATE_PAUSED) pw_stream_flush(m->stream, false);
    m->waiting = 0;
    m->is_flowing = 0;
    atomic_store(&m->recording, state == PW_STREAM_STATE_STREAMING);
    eventfd_write(m->event, 1);
}

static void on_process(void *user) {
    rmic *m = user;
    struct pw_buffer *b = pw_stream_dequeue_buffer(m->stream);
    if (!b) return;
    struct spa_data *d = &b->buffer->datas[0];
    if (d->data) {
        size_t want = d->maxsize / m->frame;
        if (b->requested && b->requested < want) want = b->requested;
        want *= m->frame;
        if (m->waiting >= bytes_of(m, LEAST_MS)) m->is_flowing = 1;
        size_t have = !m->is_flowing ? 0 : m->waiting < want ? m->waiting : want;
        memcpy(d->data, m->sound, have);
        memset((uint8_t *)d->data + have, 0, want - have);
        drop(m, have);
        if (have < want) m->is_flowing = 0;
        d->chunk->offset = 0;
        d->chunk->stride = (int32_t)m->frame;
        d->chunk->size = (uint32_t)want;
    }
    pw_stream_queue_buffer(m->stream, b);
}

static const struct pw_stream_events EVENTS = { PW_VERSION_STREAM_EVENTS, .state_changed = on_state, .process = on_process };

void rmic_close(rmic *m) {
    if (m->loop) pw_thread_loop_stop(m->loop);
    if (m->stream) pw_stream_destroy(m->stream);
    if (m->loop) pw_thread_loop_destroy(m->loop);
    if (m->event >= 0) close(m->event);
    free(m);
    pw_deinit();
}

static int start(rmic *m, const char *owner, uint32_t channels) {
    char name[80], label[80], latency[32];
    snprintf(name, sizeof name, "blood_rdp_mic_%s", owner);
    snprintf(label, sizeof label, "Microphone of %s", owner);
    snprintf(latency, sizeof latency, "%u/%u", m->rate / 100, m->rate);
    m->event = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    m->loop = pw_thread_loop_new("microphone", NULL);
    if (m->event < 0 || !m->loop) return -1;
    struct pw_properties *p = pw_properties_new(
        PW_KEY_MEDIA_CLASS, "Audio/Source", PW_KEY_NODE_NAME, name, PW_KEY_NODE_DESCRIPTION, label, PW_KEY_NODE_LATENCY, latency,
        PW_KEY_DEVICE_ICON_NAME, "audio-input-microphone",
        /* Above that of a sound card: who shares a microphone wants it used, unless the user of the desktop chose another. */
        PW_KEY_PRIORITY_SESSION, "3000", NULL);
    m->stream = pw_stream_new_simple(pw_thread_loop_get_loop(m->loop), name, p, &EVENTS, m);
    if (!m->stream) return -1;
    struct spa_audio_info_raw info = { .format = SPA_AUDIO_FORMAT_S16_LE, .rate = m->rate, .channels = channels };
    info.position[0] = channels == 1 ? SPA_AUDIO_CHANNEL_MONO : SPA_AUDIO_CHANNEL_FL;
    info.position[1] = SPA_AUDIO_CHANNEL_FR;
    uint8_t room[1024];
    struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(room, sizeof room);
    const struct spa_pod *format = spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &info);
    if (pw_stream_connect(m->stream, PW_DIRECTION_OUTPUT, PW_ID_ANY, PW_STREAM_FLAG_MAP_BUFFERS, &format, 1) < 0) return -1;
    return pw_thread_loop_start(m->loop);
}

/* `rmic_failed` tells later if PipeWire did not take it. */
rmic *rmic_open(const uint8_t *owner, size_t n, uint32_t rate, uint32_t channels) {
    if (rate > MAX_RATE || channels < 1 || channels * 2 > MAX_FRAME) return NULL;
    rmic *m = calloc(1, sizeof *m);
    if (!m) return NULL;
    pw_init(NULL, NULL);
    m->event = -1;
    m->rate = rate;
    m->frame = channels * 2;
    /* The name comes from the client, and other programs may do anything with it. */
    char plain[48];
    size_t at = 0;
    for (size_t i = 0; i < n && at + 1 < sizeof plain; i++) {
        uint8_t c = owner[i];
        int is_plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '.';
        plain[at++] = is_plain ? (char)c : '_';
    }
    plain[at] = 0;
    if (start(m, plain, channels) < 0) { rmic_close(m); return NULL; }
    return m;
}

int32_t rmic_fd(rmic *m) { return m->event; }

int32_t rmic_failed(rmic *m) { return atomic_load(&m->failed); }

int32_t rmic_recording(rmic *m) {
    eventfd_t seen;
    eventfd_read(m->event, &seen);
    return atomic_load(&m->recording);
}

void rmic_write(rmic *m, const uint8_t *pcm, size_t n) {
    size_t most = bytes_of(m, MOST_MS);
    n -= n % m->frame;
    if (n > most) { pcm += n - most; n = most; }
    pw_thread_loop_lock(m->loop);
    /* What is late gives way to what is new, down to the least, so that this does not happen all the time. */
    if (m->waiting + n > most) {
        size_t keep = n < bytes_of(m, LEAST_MS) ? bytes_of(m, LEAST_MS) - n : 0;
        if (m->waiting > keep) drop(m, m->waiting - keep);
    }
    memcpy(m->sound + m->waiting, pcm, n);
    m->waiting += n;
    pw_thread_loop_unlock(m->loop);
}
