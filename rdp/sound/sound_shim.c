/* Default-sink monitor capture over libpulse (PulseAudio / PipeWire).
 * No global state: one refcounted rs_hub runs a pa_threaded_mainloop and fans out
 * non-silent 44.1 kHz s16le stereo PCM to each client's bounded ring buffer + eventfd. */
#include <pulse/pulseaudio.h>
#include <sys/eventfd.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>

#define RS_SAMPLE_RATE 44100u
#define RS_CHANNELS 2u
#define RS_FRAME_BYTES 4u
/* 20 ms fragment size, aligned to 4-byte frames. */
#define RS_FRAG_BYTES ((RS_SAMPLE_RATE * RS_FRAME_BYTES * 20u) / 1000u)
/* 120 ms bounded ring per client so a slow client never stalls others. */
#define RS_RING_BYTES ((RS_SAMPLE_RATE * RS_FRAME_BYTES * 120u) / 1000u)
/* Wait 160 ms of silence before sending SNDC_CLOSE and going completely quiet. */
#define RS_SILENCE_GRACE_BYTES ((RS_SAMPLE_RATE * RS_FRAME_BYTES * 160u) / 1000u)
#define RS_MAX_LISTENERS 64

typedef struct rs_hub rs_hub;

typedef struct rs_listener {
    rs_hub *hub;
    int efd;
    pthread_mutex_t lock;
    uint8_t ring[RS_RING_BYTES];
    size_t head;
    size_t len;
    int pending_close;
    int signaled;
} rs_listener;

struct rs_hub {
    pthread_mutex_t list_lock;
    int refs;
    atomic_int ready;
    atomic_int failed;
    int active;
    size_t silence_bytes;
    char source_name[512];
    int explicit_source;

    pa_threaded_mainloop *ml;
    pa_context *ctx;
    pa_stream *stream;

    rs_listener *listeners[RS_MAX_LISTENERS];
    size_t listener_count;
};

static int is_silence(const uint8_t *data, size_t nbytes) {
    size_t samples = nbytes / 2u;
    const int16_t *s = (const int16_t *)data;
    for (size_t i = 0; i < samples; i++) {
        int32_t v = s[i];
        if (v > 2 || v < -2) return 0;
    }
    return 1;
}

static void signal_efd(int efd) {
    uint64_t one = 1;
    ssize_t r;
    do { r = write(efd, &one, sizeof(one)); } while (r < 0 && errno == EINTR);
}

static void drain_efd(int efd) {
    uint64_t val = 0;
    ssize_t r;
    do { r = read(efd, &val, sizeof(val)); } while (r > 0 || (r < 0 && errno == EINTR));
}

static void listener_push(rs_listener *l, const uint8_t *data, size_t nbytes, int close_now) {
    pthread_mutex_lock(&l->lock);
    if (nbytes > 0) {
        if (nbytes >= RS_RING_BYTES) {
            data += nbytes - RS_RING_BYTES;
            nbytes = RS_RING_BYTES;
            l->head = 0;
            l->len = 0;
        } else if (l->len + nbytes > RS_RING_BYTES) {
            size_t drop = l->len + nbytes - RS_RING_BYTES;
            drop -= drop % RS_FRAME_BYTES;
            if (drop < l->len + nbytes - RS_RING_BYTES) drop += RS_FRAME_BYTES;
            if (drop > l->len) drop = l->len;
            l->head = (l->head + drop) % RS_RING_BYTES;
            l->len -= drop;
        }
        size_t tail = (l->head + l->len) % RS_RING_BYTES;
        size_t first = RS_RING_BYTES - tail;
        if (first > nbytes) first = nbytes;
        memcpy(l->ring + tail, data, first);
        if (nbytes > first) memcpy(l->ring, data + first, nbytes - first);
        l->len += nbytes;
    }
    if (close_now) l->pending_close = 1;
    if (!l->signaled && (l->len >= RS_FRAME_BYTES || l->pending_close)) {
        l->signaled = 1;
        signal_efd(l->efd);
    }
    pthread_mutex_unlock(&l->lock);
}

static void broadcast(rs_hub *h, const uint8_t *data, size_t nbytes, int close_now) {
    pthread_mutex_lock(&h->list_lock);
    for (size_t i = 0; i < h->listener_count; i++) {
        listener_push(h->listeners[i], data, nbytes, close_now);
    }
    pthread_mutex_unlock(&h->list_lock);
}

static void stream_read_cb(pa_stream *s, size_t nbytes, void *userdata) {
    (void)nbytes;
    rs_hub *h = userdata;
    while (pa_stream_readable_size(s) > 0) {
        const void *ptr = NULL;
        size_t avail = 0;
        if (pa_stream_peek(s, &ptr, &avail) < 0) break;
        if (avail == 0) break;

        pthread_mutex_lock(&h->list_lock);
        size_t count = h->listener_count;
        pthread_mutex_unlock(&h->list_lock);

        if (count > 0) {
            if (!ptr) {
                /* Hole in the stream: counts as silence. */
                if (h->active) {
                    h->silence_bytes += avail;
                    if (h->silence_bytes >= RS_SILENCE_GRACE_BYTES) {
                        h->active = 0;
                        broadcast(h, NULL, 0, 1);
                    }
                }
            } else {
                const uint8_t *bytes = ptr;
                size_t usable = avail - (avail % RS_FRAME_BYTES);
                if (usable > 0) {
                    if (!is_silence(bytes, usable)) {
                        h->active = 1;
                        h->silence_bytes = 0;
                        broadcast(h, bytes, usable, 0);
                    } else if (h->active) {
                        h->silence_bytes += usable;
                        if (h->silence_bytes < RS_SILENCE_GRACE_BYTES) {
                            broadcast(h, bytes, usable, 0);
                        } else {
                            h->active = 0;
                            broadcast(h, NULL, 0, 1);
                        }
                    }
                }
            }
        }
        pa_stream_drop(s);
    }
}

/* Captures only while somebody listens. Needs the main loop's lock, so the last word is always right. */
static void update_cork(rs_hub *h) {
    pthread_mutex_lock(&h->list_lock);
    int cork = h->listener_count == 0;
    pthread_mutex_unlock(&h->list_lock);
    if (!h->stream || pa_stream_get_state(h->stream) != PA_STREAM_READY) return;
    if (pa_stream_is_corked(h->stream) == cork) return;
    pa_operation *op = pa_stream_cork(h->stream, cork, NULL, NULL);
    if (op) pa_operation_unref(op);
}

static void stream_state_cb(pa_stream *s, void *userdata) {
    rs_hub *h = userdata;
    pa_stream_state_t st = pa_stream_get_state(s);
    if (st == PA_STREAM_READY) {
        atomic_store(&h->ready, 1);
        update_cork(h); /* somebody may have come or gone since it was asked for */
    } else if (st == PA_STREAM_FAILED || st == PA_STREAM_TERMINATED) {
        if (st == PA_STREAM_FAILED) atomic_store(&h->ready, 0);
    }
}

static void connect_record_stream(rs_hub *h, const char *source_name) {
    if (!source_name || !source_name[0]) return;
    if (h->stream && strcmp(h->source_name, source_name) == 0) return;

    if (h->stream) {
        pa_stream_disconnect(h->stream);
        pa_stream_unref(h->stream);
        h->stream = NULL;
    }

    if (source_name != h->source_name) {
        strncpy(h->source_name, source_name, sizeof(h->source_name) - 1);
        h->source_name[sizeof(h->source_name) - 1] = 0;
    }

    pa_sample_spec ss;
    ss.format = PA_SAMPLE_S16LE;
    ss.rate = RS_SAMPLE_RATE;
    ss.channels = RS_CHANNELS;

    pa_stream *s = pa_stream_new(h->ctx, "blood-rdp-capture", &ss, NULL);
    if (!s) return;

    pa_buffer_attr attr;
    attr.maxlength = RS_FRAG_BYTES * 4u;
    attr.tlength = (uint32_t)-1;
    attr.prebuf = (uint32_t)-1;
    attr.minreq = (uint32_t)-1;
    attr.fragsize = RS_FRAG_BYTES;

    pa_stream_set_read_callback(s, stream_read_cb, h);
    pa_stream_set_state_callback(s, stream_state_cb, h);

    pthread_mutex_lock(&h->list_lock);
    int cork = h->listener_count == 0 ? 1 : 0;
    pthread_mutex_unlock(&h->list_lock);

    pa_stream_flags_t flags = (pa_stream_flags_t)(
        PA_STREAM_ADJUST_LATENCY |
        PA_STREAM_INTERPOLATE_TIMING |
        PA_STREAM_AUTO_TIMING_UPDATE |
        (cork ? PA_STREAM_START_CORKED : 0));

    if (pa_stream_connect_record(s, h->source_name, &attr, flags) < 0) {
        pa_stream_unref(s);
        return;
    }
    h->stream = s;
}

static void sink_info_cb(pa_context *c, const pa_sink_info *info, int eol, void *userdata) {
    (void)c;
    if (eol > 0 || !info) return;
    rs_hub *h = userdata;
    if (info->monitor_source_name && info->monitor_source_name[0]) {
        connect_record_stream(h, info->monitor_source_name);
    }
}

static void server_info_cb(pa_context *c, const pa_server_info *info, void *userdata) {
    rs_hub *h = userdata;
    if (!info || !info->default_sink_name || !info->default_sink_name[0]) return;
    pa_operation *op = pa_context_get_sink_info_by_name(c, info->default_sink_name, sink_info_cb, h);
    if (op) pa_operation_unref(op);
}

static void query_default_sink(rs_hub *h) {
    if (h->explicit_source) {
        connect_record_stream(h, h->source_name);
        return;
    }
    pa_operation *op = pa_context_get_server_info(h->ctx, server_info_cb, h);
    if (op) pa_operation_unref(op);
}

static void subscribe_cb(pa_context *c, pa_subscription_event_type_t t, uint32_t idx, void *userdata) {
    (void)c;
    (void)idx;
    rs_hub *h = userdata;
    if ((t & PA_SUBSCRIPTION_EVENT_FACILITY_MASK) == PA_SUBSCRIPTION_EVENT_SERVER) {
        if (!h->explicit_source) query_default_sink(h);
    }
}

static void context_state_cb(pa_context *c, void *userdata) {
    rs_hub *h = userdata;
    pa_context_state_t st = pa_context_get_state(c);
    if (st == PA_CONTEXT_READY) {
        atomic_store(&h->ready, 1);
        pa_context_set_subscribe_callback(c, subscribe_cb, h);
        pa_operation *op = pa_context_subscribe(c, PA_SUBSCRIPTION_MASK_SERVER, NULL, NULL);
        if (op) pa_operation_unref(op);
        query_default_sink(h);
    } else if (st == PA_CONTEXT_FAILED || st == PA_CONTEXT_TERMINATED) {
        atomic_store(&h->ready, 0);
        if (st == PA_CONTEXT_FAILED) atomic_store(&h->failed, 1);
    }
}

/* Drops the connection to the sound server. Needs the main loop's lock if that runs. */
static void hub_disconnect(rs_hub *h) {
    if (h->stream) {
        pa_stream_disconnect(h->stream);
        pa_stream_unref(h->stream);
        h->stream = NULL;
    }
    if (h->ctx) {
        pa_context_set_state_callback(h->ctx, NULL, NULL);
        pa_context_disconnect(h->ctx);
        pa_context_unref(h->ctx);
        h->ctx = NULL;
    }
}

/* Starts to connect. If that fails, now or later, the next listener makes another attempt. */
static void hub_connect(rs_hub *h) {
    hub_disconnect(h);
    atomic_store(&h->failed, 0);
    h->ctx = pa_context_new(pa_threaded_mainloop_get_api(h->ml), "blood-rdp-server");
    if (h->ctx) {
        pa_context_set_state_callback(h->ctx, context_state_cb, h);
        if (pa_context_connect(h->ctx, NULL, PA_CONTEXT_NOAUTOSPAWN, NULL) == 0) return;
    }
    atomic_store(&h->failed, 1);
}

static void hub_destroy(rs_hub *h) {
    pa_threaded_mainloop_lock(h->ml);
    hub_disconnect(h);
    pa_threaded_mainloop_unlock(h->ml);
    pa_threaded_mainloop_stop(h->ml);
    pa_threaded_mainloop_free(h->ml);
    pthread_mutex_destroy(&h->list_lock);
    free(h);
}

void rp_close(rs_hub *h) {
    if (!h) return;
    pthread_mutex_lock(&h->list_lock);
    int left = --h->refs;
    pthread_mutex_unlock(&h->list_lock);
    if (left == 0) hub_destroy(h);
}

rs_hub *rp_open(void) {
    rs_hub *h = calloc(1, sizeof(*h));
    if (!h) return NULL;
    pthread_mutex_init(&h->list_lock, NULL);
    h->refs = 1;
    atomic_init(&h->ready, 0);
    atomic_init(&h->failed, 0);

    const char *env_src = getenv("PULSE_SOURCE");
    if (env_src && env_src[0]) {
        h->explicit_source = 1;
        strncpy(h->source_name, env_src, sizeof(h->source_name) - 1);
    }

    h->ml = pa_threaded_mainloop_new();
    if (!h->ml) {
        pthread_mutex_destroy(&h->list_lock);
        free(h);
        return NULL;
    }
    hub_connect(h);
    if (pa_threaded_mainloop_start(h->ml) < 0) {
        hub_disconnect(h);
        pa_threaded_mainloop_free(h->ml);
        pthread_mutex_destroy(&h->list_lock);
        free(h);
        return NULL;
    }
    return h;
}

int32_t rp_ready(rs_hub *h) {
    if (!h) return 0;
    return atomic_load(&h->ready) && !atomic_load(&h->failed) ? 1 : 0;
}

/* After a listener came or went. Looks for the sound server again if there was none. */
static void hub_update(rs_hub *h, int came) {
    pa_threaded_mainloop_lock(h->ml);
    if (came && atomic_load(&h->failed)) hub_connect(h);
    else update_cork(h);
    pa_threaded_mainloop_unlock(h->ml);
}

rs_listener *rp_listen(rs_hub *h) {
    if (!h) return NULL;
    int efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (efd < 0) return NULL;
    rs_listener *l = calloc(1, sizeof(*l));
    if (!l) {
        close(efd);
        return NULL;
    }
    l->hub = h;
    l->efd = efd;
    pthread_mutex_init(&l->lock, NULL);

    pthread_mutex_lock(&h->list_lock);
    if (h->listener_count >= RS_MAX_LISTENERS) {
        pthread_mutex_unlock(&h->list_lock);
        pthread_mutex_destroy(&l->lock);
        close(efd);
        free(l);
        return NULL;
    }
    h->listeners[h->listener_count++] = l;
    h->refs++;
    pthread_mutex_unlock(&h->list_lock);

    hub_update(h, 1);
    return l;
}

void rp_listener_close(rs_listener *l) {
    if (!l) return;
    rs_hub *h = l->hub;
    pthread_mutex_lock(&h->list_lock);
    for (size_t i = 0; i < h->listener_count; i++) {
        if (h->listeners[i] == l) {
            h->listeners[i] = h->listeners[h->listener_count - 1];
            h->listeners[h->listener_count - 1] = NULL;
            h->listener_count--;
            break;
        }
    }
    pthread_mutex_unlock(&h->list_lock);

    hub_update(h, 0);
    pthread_mutex_destroy(&l->lock);
    close(l->efd);
    free(l);
    rp_close(h);
}

int32_t rp_listener_fd(rs_listener *l) { return l ? l->efd : -1; }
int32_t rp_listener_wait(rs_listener *l, int32_t timeout_ms) { (void)l; (void)timeout_ms; return -1; }
void rp_listener_wake(rs_listener *l) { (void)l; }

uint64_t rp_listener_read(rs_listener *l, uint8_t *out, size_t cap, int32_t *closed) {
    if (closed) *closed = 0;
    if (!l) return 0;
    drain_efd(l->efd);

    pthread_mutex_lock(&l->lock);
    size_t want = cap - (cap % RS_FRAME_BYTES);
    size_t take = l->len < want ? l->len : want;
    take -= take % RS_FRAME_BYTES;
    if (take > 0) {
        size_t first = RS_RING_BYTES - l->head;
        if (first > take) first = take;
        memcpy(out, l->ring + l->head, first);
        if (take > first) memcpy(out + first, l->ring, take - first);
        l->head = (l->head + take) % RS_RING_BYTES;
        l->len -= take;
    }
    int emit_close = 0;
    if (l->len == 0 && l->pending_close) {
        emit_close = 1;
        l->pending_close = 0;
    }
    if (l->len >= RS_FRAME_BYTES || l->pending_close) {
        l->signaled = 1;
        signal_efd(l->efd);
    } else {
        l->signaled = 0;
    }
    pthread_mutex_unlock(&l->lock);

    if (closed) *closed = emit_close;
    return (uint64_t)take;
}
