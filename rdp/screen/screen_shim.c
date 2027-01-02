/* Captures an X11 display with DAMAGE, MIT-SHM and XFIXES, and plays input with XTEST, for one thread.
 *
 * The display says what changed, so nothing is polled. All requests of one grab go out together and
 * cost one round trip. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <time.h>

#include <xcb/damage.h>
#include <xcb/shm.h>
#include <xcb/xcb.h>
#include <xcb/xfixes.h>
#include <xcb/xtest.h>

enum { SPARES = 64, LEAST_MS = 50 };
/* A key that the layout leaves empty, borrowed for a character that it lacks. */
typedef struct spare {
    uint8_t code;
    xcb_keysym_t sym;
    uint64_t used; /* in ms, 0 = never */
} spare;

typedef struct rs_screen {
    xcb_connection_t *x;
    xcb_window_t root;
    uint32_t width, height;
    uint8_t damage_event, cursor_event;
    int cursor_changed;
    xcb_damage_damage_t damage;
    xcb_shm_seg_t segment;
    uint32_t *shared;
    uint16_t high_surrogate;
    /* What each key types alone and with Shift. Read when first needed. */
    xcb_keysym_t layout[256][2];
    int has_layout;
    spare spares[SPARES];
    size_t spare_count;
} rs_screen;

/* Both levels of the key get the same symbol, so that Shift and Caps Lock leave it alone. */
static void map_key(rs_screen *s, uint8_t code, xcb_keysym_t sym) {
    xcb_keysym_t both[2] = {sym, sym};
    xcb_change_keyboard_mapping(s->x, 1, code, 2, both);
}

void rs_close(rs_screen *s) {
    if (!s) return;
    for (size_t i = 0; i < s->spare_count; i++) {
        if (s->spares[i].sym) map_key(s, s->spares[i].code, XCB_NO_SYMBOL);
    }
    /* X drops what it has not read when a connection closes, such as the last keys let go of. */
    if (s->x) free(xcb_get_input_focus_reply(s->x, xcb_get_input_focus(s->x), NULL));
    if (s->shared) shmdt(s->shared);
    if (s->x) xcb_disconnect(s->x);
    free(s);
}

static int share_memory(rs_screen *s) {
    int id = shmget(IPC_PRIVATE, (size_t)s->width * s->height * 4, IPC_CREAT | 0600);
    if (id < 0) return -1;
    void *at = shmat(id, NULL, 0);
    s->shared = at == (void *)-1 ? NULL : at;
    s->segment = xcb_generate_id(s->x);
    xcb_generic_error_t *failed = NULL;
    if (s->shared) failed = xcb_request_check(s->x, xcb_shm_attach_checked(s->x, s->segment, (uint32_t)id, 0));
    shmctl(id, IPC_RMID, NULL); /* the kernel frees it once both sides are gone */
    int ok = s->shared && !failed;
    free(failed);
    return ok ? 0 : -1;
}

/* An empty name means $DISPLAY, and an empty cookie the one in the user's Xauthority file. Needs 32 bits
 * per pixel, and a display on this machine. */
rs_screen *rs_open(const uint8_t *name, size_t n, const uint8_t *cookie, size_t cookies) {
    char text[256];
    if (n >= sizeof text) return NULL;
    memcpy(text, name, n);
    text[n] = 0;
    rs_screen *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    int index = 0;
    char kind[] = "MIT-MAGIC-COOKIE-1";
    xcb_auth_info_t pass = {.namelen = sizeof kind - 1, .name = kind, .datalen = (int)cookies, .data = (char *)cookie};
    s->x = xcb_connect_to_display_with_auth_info(n ? text : NULL, cookies ? &pass : NULL, &index);
    if (xcb_connection_has_error(s->x)) goto fail;
    xcb_screen_iterator_t screens = xcb_setup_roots_iterator(xcb_get_setup(s->x));
    while (index-- > 0 && screens.rem > 1) xcb_screen_next(&screens);
    s->root = screens.data->root;
    s->width = screens.data->width_in_pixels;
    s->height = screens.data->height_in_pixels;
    if (screens.data->root_depth < 24) goto fail;

    const xcb_query_extension_reply_t *damage = xcb_get_extension_data(s->x, &xcb_damage_id);
    const xcb_query_extension_reply_t *shm = xcb_get_extension_data(s->x, &xcb_shm_id);
    const xcb_query_extension_reply_t *fixes = xcb_get_extension_data(s->x, &xcb_xfixes_id);
    const xcb_query_extension_reply_t *test = xcb_get_extension_data(s->x, &xcb_test_id);
    if (!damage || !damage->present || !shm || !shm->present || !test || !test->present || !fixes || !fixes->present) goto fail;
    s->damage_event = damage->first_event + XCB_DAMAGE_NOTIFY;
    s->cursor_event = fixes->first_event + XCB_XFIXES_CURSOR_NOTIFY;
    /* Both extensions insist on hearing the client's version first. */
    free(xcb_xfixes_query_version_reply(s->x, xcb_xfixes_query_version(s->x, 5, 0), NULL));
    free(xcb_damage_query_version_reply(s->x, xcb_damage_query_version(s->x, 1, 1), NULL));
    if (share_memory(s) != 0) goto fail;

    uint32_t events = XCB_EVENT_MASK_STRUCTURE_NOTIFY;
    xcb_change_window_attributes(s->x, s->root, XCB_CW_EVENT_MASK, &events);
    s->damage = xcb_generate_id(s->x);
    xcb_damage_create(s->x, s->damage, s->root, XCB_DAMAGE_REPORT_LEVEL_DELTA_RECTANGLES);
    xcb_xfixes_select_cursor_input(s->x, s->root, XCB_XFIXES_CURSOR_NOTIFY_MASK_DISPLAY_CURSOR);
    s->cursor_changed = 1;
    xcb_test_grab_control(s->x, 1); /* go on while another client holds a server grab */
    xcb_flush(s->x);
    return s;
fail:
    rs_close(s);
    return NULL;
}

int32_t rs_fd(rs_screen *s) { return xcb_get_file_descriptor(s->x); }
int32_t rs_wait(rs_screen *s, int32_t timeout_ms) { (void)s; (void)timeout_ms; return -1; }
void rs_wake(rs_screen *s) { (void)s; }
void rs_wheel(rs_screen *s, int32_t delta, int32_t horizontal) { (void)s; (void)delta; (void)horizontal; }
uint32_t rs_width(rs_screen *s) { return s->width; }
uint32_t rs_height(rs_screen *s) { return s->height; }

static void join(uint32_t *r, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    uint32_t right = r[0] + r[2] > x + w ? r[0] + r[2] : x + w;
    uint32_t bottom = r[1] + r[3] > y + h ? r[1] + r[3] : y + h;
    r[0] = r[0] < x ? r[0] : x;
    r[1] = r[1] < y ? r[1] : y;
    r[2] = right - r[0];
    r[3] = bottom - r[1];
}

static int resize_screen(rs_screen *s, uint32_t width, uint32_t height) {
    if (s->shared) {
        xcb_shm_detach(s->x, s->segment);
        shmdt(s->shared);
        s->shared = NULL;
    }
    s->width = width;
    s->height = height;
    if (share_memory(s) != 0) return -1;
    xcb_damage_subtract(s->x, s->damage, XCB_NONE, XCB_NONE);
    xcb_flush(s->x);
    return 0;
}

/* Writes what changed since the last call as x, y, width, height, without waiting, and returns how
 * many rectangles that is. Once `rects` is full, the last one grows. -1: the display is gone. -2: it
 * changed size and the shared memory was reopened at the new size. */
int64_t rs_collect(rs_screen *s, uint32_t *rects, size_t n) {
    size_t count = 0, room = n / 4;
    uint32_t new_w = s->width, new_h = s->height;
    xcb_generic_event_t *event;
    while ((event = xcb_poll_for_event(s->x))) {
        uint8_t type = event->response_type & 0x7F;
        if (type == s->damage_event) {
            xcb_rectangle_t a = ((xcb_damage_notify_event_t *)event)->area;
            uint32_t x = a.x < 0 ? 0 : (uint32_t)a.x, y = a.y < 0 ? 0 : (uint32_t)a.y;
            if (count < room) {
                uint32_t *r = rects + count++ * 4;
                r[0] = x, r[1] = y, r[2] = a.width, r[3] = a.height;
            } else if (room) {
                join(rects + (room - 1) * 4, x, y, a.width, a.height);
            }
        } else if (type == s->cursor_event) {
            s->cursor_changed = 1;
        } else if (type == XCB_CONFIGURE_NOTIFY) {
            xcb_configure_notify_event_t *c = (xcb_configure_notify_event_t *)event;
            if (c->window == s->root && c->width > 0 && c->height > 0) {
                new_w = c->width;
                new_h = c->height;
            }
        } else if (type == XCB_MAPPING_NOTIFY) {
            /* A new keyboard layout, unlike a borrowed key, changes many keys at once. */
            if (((xcb_mapping_notify_event_t *)event)->count > 1) s->has_layout = 0;
        }
        free(event);
    }
    if (xcb_connection_has_error(s->x)) return -1;
    if (new_w != s->width || new_h != s->height) {
        return resize_screen(s, new_w, new_h) == 0 ? -2 : -1;
    }
    return (int64_t)count;
}

/* If the pointer got a new shape since the last call, writes its width, height and the pixel that
 * points to `head` and its pixels to `pixels`, and returns 1. Their alpha is multiplied in. Returns 2
 * for a new shape that cannot be read: X guards the cursors of clients that are gone. */
int32_t rs_cursor(rs_screen *s, uint32_t *head, size_t heads, uint32_t *pixels, size_t count) {
    if (!s->cursor_changed || heads < 4) return 0;
    s->cursor_changed = 0;
    xcb_xfixes_get_cursor_image_reply_t *r =
        xcb_xfixes_get_cursor_image_reply(s->x, xcb_xfixes_get_cursor_image(s->x), NULL);
    if (!r) return 2;
    size_t size = (size_t)r->width * r->height;
    int fits = size <= count && size <= (size_t)xcb_xfixes_get_cursor_image_cursor_image_length(r);
    if (fits) {
        head[0] = r->width, head[1] = r->height, head[2] = r->xhot, head[3] = r->yhot;
        memcpy(pixels, xcb_xfixes_get_cursor_image_cursor_image(r), size * 4);
    }
    free(r);
    return fits ? 1 : 2;
}

/* Whether the display changed size, which the next `rs_collect` will report. */
static int has_new_size(rs_screen *s) {
    xcb_get_geometry_reply_t *now = xcb_get_geometry_reply(s->x, xcb_get_geometry(s->x, s->root), NULL);
    int changed = now && (now->width != s->width || now->height != s->height);
    free(now);
    return changed;
}

/* Copies the given rectangles of the display into `pixels`, a frame of the whole display. */
int32_t rs_grab(rs_screen *s, const uint32_t *rects, size_t n, uint32_t *pixels, size_t count) {
    enum { MOST = 64 };
    if (count < (size_t)s->width * s->height) return -1;
    for (size_t i = 0; i < n / 4; i++) {
        const uint32_t *r = rects + i * 4;
        if ((uint64_t)r[0] + r[2] > s->width || (uint64_t)r[1] + r[3] > s->height) return -1;
    }
    /* Start over before reading, so a change during the grab is reported again. */
    xcb_damage_subtract(s->x, s->damage, XCB_NONE, XCB_NONE);
    for (size_t next = 0; next < n / 4;) {
        xcb_shm_get_image_cookie_t cookies[MOST];
        const uint32_t *taken[MOST];
        size_t offsets[MOST], offset = 0, batch = 0;
        for (; next < n / 4 && batch < MOST; next++) {
            const uint32_t *r = rects + next * 4;
            size_t size = (size_t)r[2] * r[3];
            if (size == 0) continue;
            /* Rectangles that overlap can need more room than the whole display. */
            if (offset + size > (size_t)s->width * s->height) break;
            taken[batch] = r;
            offsets[batch] = offset;
            cookies[batch++] = xcb_shm_get_image_unchecked(s->x, s->root, (int16_t)r[0], (int16_t)r[1], (uint16_t)r[2],
                                                     (uint16_t)r[3], ~0u, XCB_IMAGE_FORMAT_Z_PIXMAP, s->segment,
                                                     (uint32_t)(offset * 4));
            offset += size;
        }
        int failed = 0;
        for (size_t i = 0; i < batch; i++) {
            xcb_shm_get_image_reply_t *reply = xcb_shm_get_image_reply(s->x, cookies[i], NULL);
            const uint32_t *r = taken[i];
            if (!reply) { failed = 1; continue; }
            free(reply);
            for (uint32_t row = 0; row < r[3]; row++) {
                const uint32_t *in = s->shared + offsets[i] + (size_t)row * r[2];
                uint32_t *out = pixels + (size_t)(r[1] + row) * s->width + r[0];
                for (uint32_t c = 0; c < r[2]; c++) out[c] = in[c] | 0xFF000000u;
            }
        }
        if (failed) return has_new_size(s) ? 0 : -1;
    }
    return 0;
}

static void fake(rs_screen *s, uint8_t type, uint8_t detail, int16_t x, int16_t y) {
    xcb_test_fake_input(s->x, type, detail, XCB_CURRENT_TIME, s->root, x, y, 0);
}

void rs_key(rs_screen *s, uint32_t code, int32_t down) {
    fake(s, down ? XCB_KEY_PRESS : XCB_KEY_RELEASE, (uint8_t)code, 0, 0);
}
void rs_button(rs_screen *s, uint32_t button, int32_t down) {
    fake(s, down ? XCB_BUTTON_PRESS : XCB_BUTTON_RELEASE, (uint8_t)button, 0, 0);
}
void rs_move(rs_screen *s, int32_t x, int32_t y) { fake(s, XCB_MOTION_NOTIFY, 0, (int16_t)x, (int16_t)y); }

/* Presses Num Lock and Caps Lock if they differ from the client's. */
void rs_locks(rs_screen *s, int32_t num, int32_t caps) {
    xcb_query_pointer_reply_t *p = xcb_query_pointer_reply(s->x, xcb_query_pointer(s->x, s->root), NULL);
    if (!p) return;
    if (!(p->mask & XCB_MOD_MASK_2) != !num) { rs_key(s, 77, 1); rs_key(s, 77, 0); }
    if (!(p->mask & XCB_MOD_MASK_LOCK) != !caps) { rs_key(s, 66, 1); rs_key(s, 66, 0); }
    free(p);
}

static xcb_keysym_t unicode_to_keysym(uint32_t cp) {
    switch (cp) {
    case 0x08: return 0xFF08u; /* BackSpace */
    case 0x09: return 0xFF09u; /* Tab */
    case 0x0A: return 0xFF0Au; /* Linefeed */
    case 0x0D: return 0xFF0Du; /* Return */
    case 0x1B: return 0xFF1Bu; /* Escape */
    case 0x7F: return 0xFFFFu; /* Delete */
    default: break;
    }
    if (cp < 0x20u) return 0;
    if (cp <= 0x7Eu || (cp >= 0xA0u && cp <= 0xFFu)) return cp;
    if (cp >= 0x100u && cp <= 0x10FFFFu) return 0x01000000u | cp;
    return 0;
}

static void read_layout(rs_screen *s) {
    const xcb_setup_t *setup = xcb_get_setup(s->x);
    uint8_t first = setup->min_keycode, count = (uint8_t)(setup->max_keycode - first + 1);
    xcb_get_keyboard_mapping_reply_t *map =
        xcb_get_keyboard_mapping_reply(s->x, xcb_get_keyboard_mapping(s->x, first, count), NULL);
    if (!map) return;
    const xcb_keysym_t *syms = xcb_get_keyboard_mapping_keysyms(map);
    size_t per = map->keysyms_per_keycode;
    memset(s->layout, 0, sizeof s->layout);
    s->spare_count = 0;
    for (size_t i = count; i-- > 0;) {
        size_t used = 0;
        for (size_t j = 0; j < per; j++) {
            used += syms[i * per + j] != XCB_NO_SYMBOL;
            if (j < 2) s->layout[first + i][j] = syms[i * per + j];
        }
        if (!used && s->spare_count < SPARES) s->spares[s->spare_count++] = (spare){.code = (uint8_t)(first + i)};
    }
    s->has_layout = 1;
    free(map);
}

static uint64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

/* Types `sym` the way a person would, if the layout has it and no other modifier is down. */
static int type_plain(rs_screen *s, xcb_keysym_t sym) {
    enum { SHIFT_KEY = 50, NUM_LOCK = XCB_MOD_MASK_2, BUTTONS = 0x1F00 };
    for (uint32_t code = 0; code < 256; code++) {
        int shift = s->layout[code][0] != sym;
        if (shift && s->layout[code][1] != sym) continue;
        xcb_query_pointer_reply_t *p = xcb_query_pointer_reply(s->x, xcb_query_pointer(s->x, s->root), NULL);
        int is_free = p && !(p->mask & ~(NUM_LOCK | BUTTONS));
        free(p);
        if (!is_free) return 0;
        if (shift) rs_key(s, SHIFT_KEY, 1);
        rs_key(s, code, 1);
        rs_key(s, code, 0);
        if (shift) rs_key(s, SHIFT_KEY, 0);
        return 1;
    }
    return 0;
}

/* The spare key for `sym`, or 0. Programs look a key up only when they get to its event, so one that
 * was just used must keep its symbol for a moment. With this many keys that rarely means waiting. */
static uint8_t key_for(rs_screen *s, xcb_keysym_t sym) {
    if (!s->spare_count) return 0;
    spare *oldest = s->spares;
    for (size_t i = 0; i < s->spare_count; i++) {
        spare *k = s->spares + i;
        if (k->sym == sym) {
            k->used = now_ms();
            return k->code;
        }
        if (k->used < oldest->used) oldest = k;
    }
    uint64_t age = now_ms() - oldest->used;
    if (age < LEAST_MS) {
        xcb_flush(s->x);
        nanosleep(&(struct timespec){.tv_nsec = (long)(LEAST_MS - age) * 1000000}, NULL);
    }
    map_key(s, oldest->code, sym);
    oldest->sym = sym;
    oldest->used = now_ms();
    return oldest->code;
}

/* Types one UTF-16 unit. The first half of a pair only waits for the second. */
void rs_unicode(rs_screen *s, uint32_t unit) {
    uint32_t cp = unit & 0xFFFF;
    if (cp >= 0xD800 && cp < 0xDC00) {
        s->high_surrogate = (uint16_t)cp;
        return;
    }
    if (cp >= 0xDC00 && cp < 0xE000) {
        if (!s->high_surrogate) return;
        cp = 0x10000 + ((s->high_surrogate - 0xD800u) << 10) + (cp - 0xDC00);
    }
    xcb_keysym_t sym = unicode_to_keysym(cp);
    if (!sym) return;
    if (!s->has_layout) read_layout(s);
    if (type_plain(s, sym)) return;
    uint8_t code = key_for(s, sym);
    if (!code) return;
    rs_key(s, code, 1);
    rs_key(s, code, 0);
}

void rs_flush(rs_screen *s) { xcb_flush(s->x); }
