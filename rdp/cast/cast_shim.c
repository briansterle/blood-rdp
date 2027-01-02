/* Receives the frames of a desktop over PipeWire.
 *
 * A frame stays where the desktop put it, in memory that both sides share, and only what changed is copied out of
 * it. The desktop does not draw into a frame that is kept here.
 *
 * Frames arrive on a thread of their own. A desktop without a free buffer leaves frames out, and the last one of an
 * animation would then never come. The lock of the loop guards everything in `cast`. */
#include <pipewire/pipewire.h>
#include <spa/param/tag-utils.h>
#include <spa/param/video/format-utils.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

enum { MOST_RECTS = 256, DAMAGE_RECTS = 32, MOST_POINTER = 384, TILE = 64, MOST_TILES = 256 };

typedef struct { uint32_t x, y, w, h; } rect;

typedef struct cast {
    struct pw_thread_loop *loop;
    int news; /* readable when the caller has something to fetch */
    struct pw_context *context;
    struct pw_core *core;
    struct pw_stream *stream;
    struct spa_hook listener;
    struct pw_buffer *newest;
    struct pw_buffer *taken; /* the frame that the caller copies from, often the newest */
    uint32_t width, height, format;
    int has_failed, is_resized;
    int is_new; /* all of the next frame is news */
    int has_missed; /* what the next frame says about changes leaves some out */
    uint64_t number; /* of the last buffer */
    rect changed[MOST_RECTS];
    uint32_t changes;
    int is_due; /* whether any tile of `due` is */
    uint8_t due[MOST_TILES][MOST_TILES]; /* rows of tiles that may be out of date in the caller's copy */
    int has_pointer; /* 1 if the pointer changed since the last call */
    uint32_t pointer[4]; /* width, height, hot x, hot y */
    uint32_t pixels[MOST_POINTER * MOST_POINTER];
} cast;

static void note(cast *c, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (x >= c->width || y >= c->height) return;
    if (w > c->width - x) w = c->width - x;
    if (h > c->height - y) h = c->height - y;
    if (w == 0 || h == 0) return;
    if (c->changes < MOST_RECTS) {
        c->changed[c->changes++] = (rect){x, y, w, h};
        return;
    }
    rect *last = &c->changed[MOST_RECTS - 1];
    uint32_t right = SPA_MAX(last->x + last->w, x + w), bottom = SPA_MAX(last->y + last->h, y + h);
    last->x = SPA_MIN(last->x, x);
    last->y = SPA_MIN(last->y, y);
    last->w = right - last->x;
    last->h = bottom - last->y;
}

static void note_all(cast *c) {
    c->changes = 0;
    note(c, 0, 0, c->width, c->height);
}

/* A pixel of four bytes as 0xAARRGGBB. */
static inline uint32_t argb(uint32_t pixel, uint32_t format) {
    switch (format) {
        case SPA_VIDEO_FORMAT_RGBA: case SPA_VIDEO_FORMAT_RGBx: return (pixel & 0xFF00FF00u) | (pixel >> 16 & 0xFF) | (pixel & 0xFF) << 16;
        case SPA_VIDEO_FORMAT_ARGB: return __builtin_bswap32(pixel);
        case SPA_VIDEO_FORMAT_ABGR: return pixel >> 8 | pixel << 24;
        default: return pixel;
    }
}

static void read_pointer(cast *c, struct spa_buffer *b) {
    struct spa_meta *meta = spa_buffer_find_meta(b, SPA_META_Cursor);
    if (!meta || meta->size < sizeof(struct spa_meta_cursor)) return;
    struct spa_meta_cursor *m = meta->data;
    /* Without a number it is elsewhere, and without a frame it only moved. */
    if (!spa_meta_cursor_is_valid(m) || m->bitmap_offset < sizeof *m) return;
    if (m->bitmap_offset > meta->size - sizeof(struct spa_meta_bitmap)) return;
    struct spa_meta_bitmap *bits = SPA_PTROFF(m, m->bitmap_offset, struct spa_meta_bitmap);
    uint32_t w = bits->size.width, h = bits->size.height;
    if (w > MOST_POINTER || h > MOST_POINTER || bits->format == SPA_VIDEO_FORMAT_UNKNOWN) w = h = 0;
    uint64_t room = meta->size - m->bitmap_offset;
    if (w && h && (bits->stride < (int32_t)(w * 4) || (uint64_t)bits->offset + (uint64_t)bits->stride * (h - 1) + w * 4 > room)) return;
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *from = SPA_PTROFF(bits, bits->offset + (size_t)bits->stride * y, uint8_t);
        for (uint32_t x = 0; x < w; x++) {
            uint32_t pixel;
            memcpy(&pixel, from + x * 4, 4);
            c->pixels[y * w + x] = argb(pixel, bits->format);
        }
    }
    c->pointer[0] = w;
    c->pointer[1] = h;
    c->pointer[2] = m->hotspot.x > 0 ? (uint32_t)m->hotspot.x : 0;
    c->pointer[3] = m->hotspot.y > 0 ? (uint32_t)m->hotspot.y : 0;
    c->has_pointer = 1;
}

static int has_frame(const cast *c, const struct spa_buffer *b) {
    if (c->width == 0 || c->height == 0 || b->n_datas < 1) return 0;
    const struct spa_data *d = &b->datas[0];
    const struct spa_meta_header *head = spa_buffer_find_meta_data(b, SPA_META_Header, sizeof *head);
    if (head && head->flags & SPA_META_HEADER_FLAG_CORRUPTED) return 0;
    if (!d->data || !d->chunk || d->chunk->size == 0 || d->chunk->flags & SPA_CHUNK_FLAG_CORRUPTED) return 0;
    if (d->chunk->stride < (int32_t)(c->width * 4)) return 0;
    return (uint64_t)d->chunk->offset + (uint64_t)d->chunk->stride * (c->height - 1) + c->width * 4 <= d->maxsize;
}

static const uint32_t *row_of(const struct pw_buffer *b, uint32_t y) {
    const struct spa_data *d = &b->buffer->datas[0];
    return (const uint32_t *)SPA_PTROFF(d->data, d->chunk->offset + (size_t)d->chunk->stride * y, uint8_t);
}

/* While all buffers are in use, a desktop leaves out frames, and GNOME forgets what changed in them. The numbers show
 * that. A desktop that does not count is never trusted. */
static void count(cast *c, const struct spa_buffer *b) {
    const struct spa_meta_header *head = spa_buffer_find_meta_data(b, SPA_META_Header, sizeof *head);
    if (!head || head->seq != c->number + 1) c->has_missed = 1;
    if (head) c->number = head->seq;
}

static void note_damage(cast *c, const struct pw_buffer *b) {
    struct spa_meta *damage = spa_buffer_find_meta(b->buffer, SPA_META_VideoDamage);
    int has_missed = c->has_missed;
    c->has_missed = 0;
    if (c->is_new || !c->newest) {
        note_all(c);
        c->is_new = 0;
        return;
    }
    if (has_missed || !damage) {
        note_all(c);
        return;
    }
    struct spa_meta_region *r;
    spa_meta_for_each(r, damage) {
        if (!spa_meta_region_is_valid(r)) break;
        int64_t x = r->region.position.x, y = r->region.position.y, w = r->region.size.width, h = r->region.size.height;
        int64_t left = SPA_MAX(x, 0), top = SPA_MAX(y, 0);
        if (x + w > left && y + h > top) note(c, (uint32_t)left, (uint32_t)top, (uint32_t)(x + w - left), (uint32_t)(y + h - top));
    }
}

static void tell(cast *c) {
    (void)eventfd_write(c->news, 1);
    pw_thread_loop_signal(c->loop, false);
}

static void on_process(void *user) {
    cast *c = user;
    struct pw_buffer *b;
    while ((b = pw_stream_dequeue_buffer(c->stream))) {
        read_pointer(c, b->buffer);
        count(c, b->buffer);
        if (c->width == 0 || c->height == 0 || !has_frame(c, b->buffer)) {
            pw_stream_queue_buffer(c->stream, b);
            continue;
        }
        note_damage(c, b);
        if (c->newest && c->newest != c->taken) pw_stream_queue_buffer(c->stream, c->newest);
        c->newest = b;
    }
    tell(c);
}

static void on_remove_buffer(void *user, struct pw_buffer *b) {
    cast *c = user;
    if (b == c->taken) c->taken = NULL;
    if (b == c->newest) c->newest = NULL;
    c->is_new = 1;
}

static void on_state(void *user, enum pw_stream_state old, enum pw_stream_state state, const char *error) {
    (void)old;
    (void)error;
    cast *c = user;
    if (state != PW_STREAM_STATE_ERROR && state != PW_STREAM_STATE_UNCONNECTED) return;
    c->has_failed = 1;
    tell(c);
}

static const struct spa_pod *meta_of(struct spa_pod_builder *b, uint32_t type, int size, int least, int most) {
    return spa_pod_builder_add_object(b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(type),
        SPA_PARAM_META_size, SPA_POD_CHOICE_RANGE_Int(size, least, most));
}

static int pointer_bytes(int side) { return (int)(sizeof(struct spa_meta_cursor) + sizeof(struct spa_meta_bitmap)) + side * side * 4; }

static void on_param(void *user, uint32_t id, const struct spa_pod *param) {
    cast *c = user;
    struct spa_video_info_raw info = {0};
    if (id != SPA_PARAM_Format || !param || spa_format_video_raw_parse(param, &info) < 0) return;
    if (info.size.width == 0 || info.size.height == 0 || info.size.width > 16384 || info.size.height > 16384) return;
    if (c->width != info.size.width || c->height != info.size.height) {
        if (c->taken && c->taken != c->newest) pw_stream_queue_buffer(c->stream, c->taken);
        if (c->newest) pw_stream_queue_buffer(c->stream, c->newest);
        c->taken = c->newest = NULL;
        c->is_resized = c->width != 0;
        c->width = info.size.width;
        c->height = info.size.height;
        c->changes = 0;
    }
    c->format = info.format;
    c->is_new = 1;
    uint8_t room[2048];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(room, sizeof room);
    int region = sizeof(struct spa_meta_region);
    const struct spa_pod *params[] = {
        spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 2, 16),
            SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int(1 << SPA_DATA_MemFd | 1 << SPA_DATA_MemPtr)),
        meta_of(&b, SPA_META_Header, sizeof(struct spa_meta_header), sizeof(struct spa_meta_header), sizeof(struct spa_meta_header)),
        meta_of(&b, SPA_META_VideoDamage, region * DAMAGE_RECTS, region, region * DAMAGE_RECTS),
        meta_of(&b, SPA_META_Cursor, pointer_bytes(MOST_POINTER), pointer_bytes(1), pointer_bytes(MOST_POINTER)),
    };
    pw_stream_update_params(c->stream, params, SPA_N_ELEMENTS(params));
    tell(c);
}

static const struct pw_stream_events EVENTS = {
    PW_VERSION_STREAM_EVENTS, .state_changed = on_state, .param_changed = on_param, .process = on_process, .remove_buffer = on_remove_buffer,
};

/* Takes frames of any size, where a screen without one takes `usual`, and never asks for fewer of them than there
 * are. Some desktops only know rates above zero. */
static const struct spa_pod *format_of(struct spa_pod_builder *b, struct spa_rectangle usual, int is_plain) {
    struct spa_pod_frame frame;
    struct spa_fraction none = {0, 1}, one = {1, 1}, most = {1000, 1};
    struct spa_rectangle least = {1, 1}, largest = {16384, 16384};
    spa_pod_builder_push_object(b, &frame, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
    spa_pod_builder_add(b, SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
        SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(5, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRA, SPA_VIDEO_FORMAT_RGBx, SPA_VIDEO_FORMAT_RGBA),
        SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&usual, &least, &largest), SPA_FORMAT_VIDEO_framerate, SPA_POD_Fraction(&none), 0);
    if (is_plain) spa_pod_builder_add(b, SPA_FORMAT_VIDEO_maxFramerate, SPA_POD_Fraction(&none), 0);
    else spa_pod_builder_add(b, SPA_FORMAT_VIDEO_maxFramerate, SPA_POD_CHOICE_RANGE_Fraction(&most, &one, &most), 0);
    return spa_pod_builder_pop(b, &frame);
}

/* How large GNOME is to draw on a screen that it makes for us, in percent. */
static const struct spa_pod *scale_of(struct spa_pod_builder *b, uint32_t scale) {
    char text[16];
    snprintf(text, sizeof text, "%u.%02u", scale / 100, scale % 100);
    struct spa_pod_frame frame;
    struct spa_dict_item item = SPA_DICT_ITEM_INIT("org.gnome.preferred-scale", text);
    spa_tag_build_start(b, &frame, SPA_PARAM_Tag, SPA_DIRECTION_INPUT);
    spa_tag_build_add_dict(b, &SPA_DICT_INIT(&item, 1));
    return spa_tag_build_end(b, &frame);
}

static int start(cast *c, int32_t remote, uint32_t node, struct spa_rectangle usual, uint32_t scale) {
    c->news = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (c->news >= 0) c->loop = pw_thread_loop_new("frames", NULL);
    if (c->loop) c->context = pw_context_new(pw_thread_loop_get_loop(c->loop), NULL, 0);
    if (!c->context) {
        if (remote >= 0) close(remote);
        return -1;
    }
    /* PipeWire closes the descriptor. */
    c->core = remote >= 0 ? pw_context_connect_fd(c->context, remote, NULL, 0) : pw_context_connect(c->context, NULL, 0);
    if (!c->core) return -1;
    c->stream = pw_stream_new(c->core, "blood-rdp-server", pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture", PW_KEY_MEDIA_ROLE, "Screen", NULL));
    if (!c->stream) return -1;
    pw_stream_add_listener(c->stream, &c->listener, &EVENTS, c);
    uint8_t room[2048];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(room, sizeof room);
    const struct spa_pod *params[] = {format_of(&b, usual, 1), format_of(&b, usual, 0), scale_of(&b, scale)};
    return pw_stream_connect(c->stream, PW_DIRECTION_INPUT, node, PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_DONT_RECONNECT, params, 3);
}

static void finish(cast *c) {
    if (c->loop) pw_thread_loop_stop(c->loop);
    if (c->stream) pw_stream_destroy(c->stream);
    if (c->core) pw_core_disconnect(c->core);
    if (c->context) pw_context_destroy(c->context);
    if (c->loop) pw_thread_loop_destroy(c->loop);
    if (c->news >= 0) close(c->news);
    free(c);
    pw_deinit();
}

/* Waits until the size of the frames is agreed on, at most `ms`. */
static int settle(cast *c, int ms) {
    struct timespec end;
    if (pw_thread_loop_start(c->loop) < 0) return -1;
    pw_thread_loop_lock(c->loop);
    pw_thread_loop_get_time(c->loop, &end, (int64_t)ms * SPA_NSEC_PER_MSEC);
    while (c->width == 0 && !c->has_failed && pw_thread_loop_timed_wait_full(c->loop, &end) >= 0) {}
    int is_ready = c->width != 0 && !c->has_failed;
    pw_thread_loop_unlock(c->loop);
    return is_ready ? 0 : -1;
}

/* Connects to the frames of `node`, over the connection `remote`, which it closes, or the user's own PipeWire if
 * that is -1. A screen that is made for them gets this size and `scale` in percent. Returns NULL if they do not
 * begin within `ms`. */
cast *rc_open(int32_t remote, uint32_t node, uint32_t width, uint32_t height, uint32_t scale, int32_t ms) {
    pw_init(NULL, NULL);
    cast *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    if (start(c, remote, node, SPA_RECTANGLE(width, height), scale) >= 0 && settle(c, ms) == 0) return c;
    finish(c);
    return NULL;
}

void rc_close(cast *c) { finish(c); }

/* Readable when `rc_take` has something to do. */
int32_t rc_fd(cast *c) { return c->news; }

static uint32_t read_locked(cast *c, const uint32_t *value) {
    pw_thread_loop_lock(c->loop);
    uint32_t v = *value;
    pw_thread_loop_unlock(c->loop);
    return v;
}

uint32_t rc_width(cast *c) { return read_locked(c, &c->width); }
uint32_t rc_height(cast *c) { return read_locked(c, &c->height); }

/* Notes which tiles of the caller's copy `r` makes out of date. */
static void make_due(cast *c, rect r) {
    for (uint32_t y = r.y / TILE; y <= (r.y + r.h - 1) / TILE && y < MOST_TILES; y++)
        for (uint32_t x = r.x / TILE; x <= (r.x + r.w - 1) / TILE && x < MOST_TILES; x++) c->due[y][x] = 1;
    c->is_due = 1;
}

/* Takes the newest frame. Returns 0, -1 if the frames ended, or -2 if they have another size now. */
int32_t rc_take(cast *c) {
    eventfd_t ignored;
    int32_t result = 0;
    pw_thread_loop_lock(c->loop);
    (void)eventfd_read(c->news, &ignored);
    if (c->has_failed) {
        result = -1;
    } else if (c->is_resized) {
        c->is_resized = 0;
        result = -2;
    } else {
        /* The caller copies from the frame that these changes lead to, even if a newer one comes. */
        if (c->taken && c->taken != c->newest) pw_stream_queue_buffer(c->stream, c->taken);
        c->taken = c->newest;
        for (uint32_t i = 0; i < c->changes; i++) make_due(c, c->changed[i]);
        c->changes = 0;
    }
    pw_thread_loop_unlock(c->loop);
    return result;
}

static void copy_row(uint32_t *restrict to, const uint32_t *restrict from, uint32_t n, uint32_t format) {
    if (format == SPA_VIDEO_FORMAT_BGRx || format == SPA_VIDEO_FORMAT_BGRA) {
        for (uint32_t i = 0; i < n; i++) to[i] = from[i] | 0xFF000000u;
    } else {
        for (uint32_t i = 0; i < n; i++) to[i] = (from[i] & 0xFF00u) | (from[i] >> 16 & 0xFF) | (from[i] & 0xFF) << 16 | 0xFF000000u;
    }
}

/* Begins to bring the caller's copy of the frame up to date, if there is anything to do. Then `rc_renew` has to follow
 * for all rows, and `rc_renewed`. */
int32_t rc_hold(cast *c, size_t room) {
    pw_thread_loop_lock(c->loop);
    if (c->is_due && !c->is_resized && c->taken && has_frame(c, c->taken->buffer) && room == (size_t)c->width * c->height
        && c->width <= TILE * MOST_TILES && c->height <= TILE * MOST_TILES) return 1;
    pw_thread_loop_unlock(c->loop);
    return 0;
}

/* Renews a row of tiles, the first line of which is `top`, and leaves those in `due` that differed. Several threads may
 * do that at once for different rows, while the one that called `rc_hold` keeps the lock. */
void rc_renew(cast *c, uint32_t top, uint32_t *pixels, size_t n) {
    uint8_t due[MOST_TILES], *differs = c->due[top / TILE];
    memcpy(due, differs, sizeof due);
    memset(differs, 0, sizeof due);
    for (uint32_t y = 0; y < n / c->width; y++) {
        const uint32_t *from = row_of(c->taken, top + y);
        uint32_t *to = pixels + (size_t)y * c->width, line[TILE];
        for (uint32_t x = 0; x < c->width; x += TILE) {
            if (!due[x / TILE]) continue;
            uint32_t w = SPA_MIN((uint32_t)TILE, c->width - x);
            copy_row(line, from + x, w, c->format);
            if (memcmp(line, to + x, w * 4) == 0) continue;
            memcpy(to + x, line, w * 4);
            differs[x / TILE] = 1;
        }
    }
}

/* Ends that. Writes what changed as x, y, width, height, and returns the number of rectangles. */
int64_t rc_renewed(cast *c, uint32_t *out, size_t n) {
    size_t count = 0;
    for (uint32_t y = 0; y < c->height; y += TILE) {
        const uint8_t *differs = c->due[y / TILE];
        for (uint32_t x = 0; x < c->width; x += TILE) {
            if (!differs[x / TILE]) continue;
            uint32_t end = x;
            while (end < c->width && differs[end / TILE]) end += TILE;
            rect r = {x, y, SPA_MIN(end, c->width) - x, SPA_MIN((uint32_t)TILE, c->height - y)};
            if (count < n / 4) {
                memcpy(out + count++ * 4, &r, sizeof r);
            } else if (count > 0) {
                /* The last one grows to cover what has no room of its own. */
                rect last;
                memcpy(&last, out + (count - 1) * 4, sizeof last);
                uint32_t right = SPA_MAX(last.x + last.w, r.x + r.w), bottom = SPA_MAX(last.y + last.h, r.y + r.h);
                last.x = SPA_MIN(last.x, r.x);
                last.y = SPA_MIN(last.y, r.y);
                last.w = right - last.x;
                last.h = bottom - last.y;
                memcpy(out + (count - 1) * 4, &last, sizeof last);
            }
            x = end;
        }
    }
    memset(c->due, 0, sizeof c->due);
    c->is_due = 0;
    pw_thread_loop_unlock(c->loop);
    return (int64_t)count;
}

/* Writes the pointer's width, height and hot spot, and its pixels with the alpha multiplied in. Returns 0 if that
 * did not change. */
int32_t rc_pointer(cast *c, uint32_t *head, size_t heads, uint32_t *pixels, size_t n) {
    pw_thread_loop_lock(c->loop);
    size_t count = (size_t)c->pointer[0] * c->pointer[1];
    int is_new = c->has_pointer && heads >= 4 && n >= count;
    if (is_new) {
        c->has_pointer = 0;
        memcpy(head, c->pointer, sizeof c->pointer);
        memcpy(pixels, c->pixels, count * sizeof *pixels);
    }
    pw_thread_loop_unlock(c->loop);
    return is_new;
}
