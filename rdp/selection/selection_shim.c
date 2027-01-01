/* Watches and owns the X11 CLIPBOARD selection via XCB and XFIXES, with no global state.
 *
 * Each server task creates its own connection so clients never share mutable state in C. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <xcb/xcb.h>
#include <xcb/xfixes.h>

enum { TEXT, PICTURE, FILES, KINDS };

/* Somebody who wants what we have on the clipboard. */
typedef struct rx_asker {
    xcb_window_t window;
    xcb_atom_t target, property;
    xcb_timestamp_t time;
} rx_asker;

enum { MOST_ASKERS = 8 };

typedef struct rx_bytes { uint8_t *data; size_t len; } rx_bytes;

typedef struct rx_selection {
    xcb_connection_t *x;
    xcb_window_t win;
    uint8_t fixes_event;
    size_t limits[KINDS];

    xcb_atom_t clipboard;
    xcb_atom_t types[KINDS];
    /* Some file managers want to read in the list itself whether the files are copied or moved. */
    xcb_atom_t gnome_files, mate_files;
    xcb_atom_t targets;
    xcb_atom_t incr;
    /* Where the current transfer arrives. The next one uses another, in case two overlap. */
    xcb_atom_t props[4];
    xcb_atom_t prop;
    unsigned turn;

    /* What we serve to X11 clients when we own CLIPBOARD. A picture may have been promised only. Then the
     * askers wait for it, and `wanted` is set until the caller knows. */
    int owning;
    int out_kind;
    int promised;
    int wanted;
    rx_asker askers[MOST_ASKERS];
    unsigned asking;
    rx_bytes out;
    rx_bytes out_list; /* the files again, for the file managers above */

    /* What we asked another X11 client for, and what to ask for instead if it makes no sense, or none. */
    int in_kind;
    xcb_atom_t in_else;

    /* In-progress INCR transfer from it. */
    int in_incr;
    int in_overflow;
    uint8_t *in_buf;
    size_t in_len;
    size_t in_cap;

    /* What arrived, waiting for Blood to collect it. */
    int has_ready;
    int ready_kind;
    uint8_t *ready_buf;
    size_t ready_len;
} rx_selection;

void rx_close(rx_selection *s) {
    if (!s) return;
    free(s->out.data);
    free(s->out_list.data);
    free(s->in_buf);
    free(s->ready_buf);
    if (s->x) xcb_disconnect(s->x);
    free(s);
}

static xcb_atom_t get_atom(xcb_connection_t *x, xcb_intern_atom_cookie_t cookie) {
    xcb_intern_atom_reply_t *reply = xcb_intern_atom_reply(x, cookie, NULL);
    if (!reply) return XCB_ATOM_NONE;
    xcb_atom_t atom = reply->atom;
    free(reply);
    return atom;
}

static xcb_intern_atom_cookie_t intern(xcb_connection_t *x, const char *name) {
    return xcb_intern_atom(x, 0, (uint16_t)strlen(name), name);
}

rx_selection *rx_open(const uint8_t *name, size_t n, const uint8_t *cookie, size_t cookies, uint64_t text_limit, uint64_t picture_limit,
                      uint64_t files_limit) {
    char text[256];
    if (n >= sizeof text || text_limit == 0 || picture_limit == 0 || files_limit == 0) return NULL;
    memcpy(text, name, n);
    text[n] = 0;

    rx_selection *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->limits[TEXT] = (size_t)text_limit;
    s->limits[PICTURE] = (size_t)picture_limit;
    s->limits[FILES] = (size_t)files_limit;

    int index = 0;
    char kind[] = "MIT-MAGIC-COOKIE-1";
    xcb_auth_info_t pass = {.namelen = sizeof kind - 1, .name = kind, .datalen = (int)cookies, .data = (char *)cookie};
    s->x = xcb_connect_to_display_with_auth_info(n ? text : NULL, cookies ? &pass : NULL, &index);
    if (xcb_connection_has_error(s->x)) goto fail;

    xcb_screen_iterator_t screens = xcb_setup_roots_iterator(xcb_get_setup(s->x));
    while (index-- > 0 && screens.rem > 1) xcb_screen_next(&screens);
    xcb_window_t root = screens.data->root;

    const xcb_query_extension_reply_t *fixes = xcb_get_extension_data(s->x, &xcb_xfixes_id);
    if (!fixes || !fixes->present) goto fail;
    s->fixes_event = fixes->first_event + XCB_XFIXES_SELECTION_NOTIFY;

    xcb_xfixes_query_version_cookie_t ver = xcb_xfixes_query_version(s->x, 5, 0);
    xcb_intern_atom_cookie_t c_clip = intern(s->x, "CLIPBOARD");
    xcb_intern_atom_cookie_t c_utf8 = intern(s->x, "UTF8_STRING");
    xcb_intern_atom_cookie_t c_png = intern(s->x, "image/png");
    xcb_intern_atom_cookie_t c_uris = intern(s->x, "text/uri-list");
    xcb_intern_atom_cookie_t c_gnome = intern(s->x, "x-special/gnome-copied-files");
    xcb_intern_atom_cookie_t c_mate = intern(s->x, "x-special/mate-copied-files");
    xcb_intern_atom_cookie_t c_targets = intern(s->x, "TARGETS");
    xcb_intern_atom_cookie_t c_incr = intern(s->x, "INCR");
    xcb_intern_atom_cookie_t c_props[4];
    static const char *const names[4] = {"BLOOD_RDP_0", "BLOOD_RDP_1", "BLOOD_RDP_2", "BLOOD_RDP_3"};
    for (int i = 0; i < 4; i++) c_props[i] = intern(s->x, names[i]);

    free(xcb_xfixes_query_version_reply(s->x, ver, NULL));
    s->clipboard = get_atom(s->x, c_clip);
    s->types[TEXT] = get_atom(s->x, c_utf8);
    s->types[PICTURE] = get_atom(s->x, c_png);
    s->types[FILES] = get_atom(s->x, c_uris);
    s->gnome_files = get_atom(s->x, c_gnome);
    s->mate_files = get_atom(s->x, c_mate);
    s->targets = get_atom(s->x, c_targets);
    s->incr = get_atom(s->x, c_incr);
    for (int i = 0; i < 4; i++) s->props[i] = get_atom(s->x, c_props[i]);
    s->prop = s->props[0];
    if (!s->clipboard || !s->types[TEXT] || !s->types[PICTURE] || !s->types[FILES] || !s->gnome_files || !s->mate_files ||
        !s->targets || !s->incr || !s->prop)
        goto fail;

    s->win = xcb_generate_id(s->x);
    uint32_t mask = XCB_EVENT_MASK_PROPERTY_CHANGE;
    xcb_create_window(s->x, XCB_COPY_FROM_PARENT, s->win, root, 0, 0, 1, 1, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, screens.data->root_visual,
                      XCB_CW_EVENT_MASK, &mask);
    xcb_xfixes_select_selection_input(s->x, s->win, s->clipboard,
                                      XCB_XFIXES_SELECTION_EVENT_MASK_SET_SELECTION_OWNER);
    xcb_flush(s->x);
    return s;

fail:
    rx_close(s);
    return NULL;
}

int32_t rx_fd(rx_selection *s) { return xcb_get_file_descriptor(s->x); }
int32_t rx_wait(rx_selection *s, int32_t timeout_ms) { (void)s; (void)timeout_ms; return -1; }
void rx_wake(rx_selection *s) { (void)s; }

static size_t limit_of(const rx_selection *s) { return s->limits[s->in_kind]; }

/* Asks the clipboard's owner. What is still on its way from earlier goes to another property. */
static void ask(rx_selection *s, xcb_atom_t target) {
    s->in_kind = target == s->types[PICTURE] ? PICTURE : target == s->types[FILES] ? FILES : TEXT;
    s->in_else = XCB_ATOM_NONE;
    s->in_incr = 0;
    s->in_len = 0;
    s->in_overflow = 0;
    s->prop = s->props[++s->turn % 4];
    xcb_convert_selection(s->x, s->win, s->clipboard, target, s->prop, XCB_CURRENT_TIME);
}

/* Files come before their names, and text before a picture of it, as from a spreadsheet. */
static void choose_target(rx_selection *s) {
    xcb_get_property_reply_t *r = xcb_get_property_reply(
        s->x, xcb_get_property(s->x, 1, s->win, s->prop, XCB_GET_PROPERTY_TYPE_ANY, 0, 1024), NULL);
    if (!r) return;
    int has_kind[KINDS] = {0};
    if (r->format == 32) {
        const xcb_atom_t *has = xcb_get_property_value(r);
        for (int i = 0; i < xcb_get_property_value_length(r) / 4; i++) {
            for (int kind = 0; kind < KINDS; kind++) has_kind[kind] |= has[i] == s->types[kind];
        }
    }
    free(r);
    xcb_atom_t other = has_kind[TEXT] ? s->types[TEXT] : has_kind[PICTURE] ? s->types[PICTURE] : XCB_ATOM_NONE;
    if (has_kind[FILES]) {
        ask(s, s->types[FILES]);
        s->in_else = other;
    } else if (other) {
        ask(s, other);
    }
}

static void deliver(rx_selection *s, const uint8_t *data, size_t len) {
    /* Browsers put the addresses of pages into the same kind of list. */
    if (s->in_kind == FILES && !memmem(data, len, "file:", 5)) {
        if (s->in_else) ask(s, s->in_else);
        return;
    }
    uint8_t *copy = NULL;
    if (len > 0) {
        copy = malloc(len);
        if (!copy) return;
        memcpy(copy, data, len);
    }
    free(s->ready_buf);
    s->ready_buf = copy;
    s->ready_len = len;
    s->ready_kind = s->in_kind;
    s->has_ready = 1;
}

static void append_incr(rx_selection *s, const uint8_t *data, size_t len) {
    if (s->in_overflow) return;
    if (len > limit_of(s) || s->in_len > limit_of(s) - len) {
        s->in_overflow = 1;
        return;
    }
    size_t needed = s->in_len + len;
    if (needed > s->in_cap) {
        size_t cap = s->in_cap ? s->in_cap * 2 : 4096;
        while (cap < needed) cap *= 2;
        if (cap > limit_of(s)) cap = limit_of(s);
        uint8_t *buf = realloc(s->in_buf, cap);
        if (!buf) { s->in_overflow = 1; return; }
        s->in_buf = buf;
        s->in_cap = cap;
    }
    memcpy(s->in_buf + s->in_len, data, len);
    s->in_len += len;
}

static void read_property(rx_selection *s, int from_incr) {
    /* Request up to limit bytes in 32-bit units, deleting the property to acknowledge INCR. */
    uint32_t long_len = (uint32_t)(limit_of(s) / 4 + 1);
    xcb_get_property_reply_t *r = xcb_get_property_reply(
        s->x, xcb_get_property(s->x, 1, s->win, s->prop, XCB_GET_PROPERTY_TYPE_ANY, 0, long_len),
        NULL);
    /* An empty property ends a transfer. One that is not there just has nothing new yet. */
    if (!r || r->type == XCB_ATOM_NONE) {
        free(r);
        return;
    }

    int raw_len = xcb_get_property_value_length(r);
    size_t len = raw_len > 0 ? (size_t)raw_len : 0;
    const uint8_t *val = xcb_get_property_value(r);

    if (!from_incr) {
        if (r->type == s->incr) {
            s->in_incr = 1;
            s->in_overflow = 0;
            s->in_len = 0;
        } else if (r->type == s->types[s->in_kind] && r->bytes_after == 0 && len <= limit_of(s)) {
            deliver(s, val, len);
        }
    } else if (len == 0) {
        size_t whole = s->in_len;
        int fits = !s->in_overflow;
        s->in_incr = 0;
        s->in_len = 0;
        s->in_overflow = 0;
        if (fits) deliver(s, s->in_buf, whole);
    } else if (r->bytes_after > 0) {
        s->in_overflow = 1;
    } else {
        append_incr(s, val, len);
    }
    free(r);
}

/* Tells an asker that the data is in `property`, or with XCB_ATOM_NONE that there is none. */
static void notify(rx_selection *s, const rx_asker *who, xcb_atom_t property) {
    xcb_selection_notify_event_t event;
    memset(&event, 0, sizeof event);
    event.response_type = XCB_SELECTION_NOTIFY;
    event.time = who->time;
    event.requestor = who->window;
    event.selection = s->clipboard;
    event.target = who->target;
    event.property = property;
    xcb_send_event(s->x, 0, who->window, XCB_EVENT_MASK_NO_EVENT, (const char *)&event);
}

static void give(rx_selection *s, const rx_asker *who) {
    size_t max_bytes = (size_t)xcb_get_maximum_request_length(s->x) * 4;
    const rx_bytes *out = who->target == s->types[s->out_kind] ? &s->out : &s->out_list;
    if (out->len + 64 > max_bytes) {
        notify(s, who, XCB_ATOM_NONE);
        return;
    }
    const uint8_t *data = out->data ? out->data : (const uint8_t *)"";
    xcb_change_property(s->x, XCB_PROP_MODE_REPLACE, who->window, who->property, who->target, 8, (uint32_t)out->len, data);
    notify(s, who, who->property);
}

static void answer_all(rx_selection *s, int have) {
    for (unsigned i = 0; i < s->asking; i++) {
        if (have) give(s, &s->askers[i]);
        else notify(s, &s->askers[i], XCB_ATOM_NONE);
    }
    s->asking = 0;
    s->wanted = 0;
}

static void handle_request(rx_selection *s, const xcb_selection_request_event_t *req) {
    rx_asker who = {.window = req->requestor, .target = req->target, .time = req->time,
                    .property = req->property == XCB_ATOM_NONE ? req->target : req->property};
    int is_list = s->out_kind == FILES && (req->target == s->gnome_files || req->target == s->mate_files);
    if (req->selection != s->clipboard || !s->owning) {
        notify(s, &who, XCB_ATOM_NONE);
    } else if (req->target == s->targets) {
        xcb_atom_t supported[4] = { s->targets, s->types[s->out_kind], s->gnome_files, s->mate_files };
        xcb_change_property(s->x, XCB_PROP_MODE_REPLACE, who.window, who.property, XCB_ATOM_ATOM, 32, s->out_kind == FILES ? 4 : 2, supported);
        notify(s, &who, who.property);
    } else if (req->target != s->types[s->out_kind] && !is_list) {
        notify(s, &who, XCB_ATOM_NONE);
    } else if (!s->promised) {
        give(s, &who);
    } else if (s->asking < MOST_ASKERS) {
        s->askers[s->asking++] = who;
        s->wanted = 1;
    } else {
        notify(s, &who, XCB_ATOM_NONE);
    }
}

/* Asks for what is there already. Without an owner nothing comes. */
void rx_look(rx_selection *s) {
    if (!s->owning) ask(s, s->targets);
    xcb_flush(s->x);
}

/* Returns -1 if nothing new arrived, or the byte length of what is ready (including 0). */
int64_t rx_poll(rx_selection *s) {
    for (;;) {
        xcb_generic_event_t *event = xcb_poll_for_event(s->x);
        if (!event) {
            /* Sending may read events too, which would not wake the caller any more. */
            xcb_flush(s->x);
            if (!(event = xcb_poll_for_queued_event(s->x))) break;
        }
        uint8_t type = event->response_type & 0x7F;
        if (type == s->fixes_event) {
            const xcb_xfixes_selection_notify_event_t *ev =
                (const xcb_xfixes_selection_notify_event_t *)event;
            if (ev->selection == s->clipboard && ev->owner != s->win && ev->owner != XCB_WINDOW_NONE) {
                ask(s, s->targets);
            }
        } else if (type == XCB_SELECTION_NOTIFY) {
            const xcb_selection_notify_event_t *ev = (const xcb_selection_notify_event_t *)event;
            if (ev->requestor != s->win || ev->selection != s->clipboard) {
                /* not for us */
            } else if (ev->target == s->targets) {
                if (ev->property == s->prop) choose_target(s);
                else if (ev->property == XCB_ATOM_NONE) ask(s, s->types[TEXT]); /* an owner that cannot tell */
            } else if (ev->property == s->prop) {
                read_property(s, 0);
            }
        } else if (type == XCB_PROPERTY_NOTIFY) {
            const xcb_property_notify_event_t *ev = (const xcb_property_notify_event_t *)event;
            if (s->in_incr && ev->window == s->win && ev->atom == s->prop &&
                ev->state == XCB_PROPERTY_NEW_VALUE) {
                read_property(s, 1);
            }
        } else if (type == XCB_SELECTION_REQUEST) {
            handle_request(s, (const xcb_selection_request_event_t *)event);
        } else if (type == XCB_SELECTION_CLEAR) {
            const xcb_selection_clear_event_t *ev = (const xcb_selection_clear_event_t *)event;
            if (ev->selection == s->clipboard) {
                s->owning = 0;
                s->promised = 0;
                answer_all(s, 0);
            }
        }
        free(event);
    }
    return s->has_ready ? (int64_t)s->ready_len : -1;
}

uint64_t rx_copy(rx_selection *s, uint8_t *out, size_t cap) {
    if (!s->has_ready) return 0;
    size_t n = s->ready_len < cap ? s->ready_len : cap;
    if (n > 0) memcpy(out, s->ready_buf, n);
    free(s->ready_buf);
    s->ready_buf = NULL;
    s->ready_len = 0;
    s->has_ready = 0;
    return (uint64_t)n;
}

uint32_t rx_kind(rx_selection *s) { return s->has_ready ? (uint32_t)s->ready_kind : TEXT; }

static void claim(rx_selection *s) {
    s->owning = 1;
    xcb_set_selection_owner(s->x, s->win, s->clipboard, XCB_CURRENT_TIME);
}

static void keep(rx_bytes *to, const uint8_t *data, size_t n) {
    free(to->data);
    *to = (rx_bytes){.data = n > 0 ? malloc(n) : NULL};
    if (!to->data) return;
    memcpy(to->data, data, n);
    to->len = n;
}

/* `more` is for the file managers that want another list of the files. */
void rx_set(rx_selection *s, uint32_t kind, const uint8_t *data, size_t n, const uint8_t *more, size_t m) {
    if (kind >= KINDS || n > s->limits[kind] || m > s->limits[kind]) return;
    keep(&s->out, data, n);
    keep(&s->out_list, more, m);
    s->out_kind = (int)kind;
    /* What was promised is not news to those who watch the clipboard. */
    if (!(s->owning && s->promised && kind == PICTURE)) claim(s);
    s->promised = 0;
    answer_all(s, kind == PICTURE);
    xcb_flush(s->x);
}

/* Claims the clipboard for a picture that is to follow when somebody wants it. */
void rx_promise(rx_selection *s) {
    answer_all(s, 0);
    keep(&s->out, NULL, 0);
    keep(&s->out_list, NULL, 0);
    s->out_kind = PICTURE;
    s->promised = 1;
    claim(s);
    xcb_flush(s->x);
}

int32_t rx_is_wanted(rx_selection *s) {
    int32_t wanted = s->wanted;
    s->wanted = 0;
    return wanted;
}

void rx_refuse(rx_selection *s) {
    answer_all(s, 0);
    xcb_flush(s->x);
}
