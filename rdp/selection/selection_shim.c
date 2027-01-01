/* Watches and owns the X11 CLIPBOARD selection via XCB and XFIXES, with no global state.
 *
 * Each server task creates its own connection so clients never share mutable state in C. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <xcb/xcb.h>
#include <xcb/xfixes.h>

typedef struct rx_selection {
    xcb_connection_t *x;
    xcb_window_t win;
    uint8_t fixes_event;
    size_t limit;

    xcb_atom_t clipboard;
    xcb_atom_t utf8_string;
    xcb_atom_t targets;
    xcb_atom_t incr;
    /* Where the current transfer arrives. The next one uses another, in case two overlap. */
    xcb_atom_t props[4];
    xcb_atom_t prop;
    unsigned turn;

    /* Text served to X11 clients when we own CLIPBOARD. */
    int owning;
    uint8_t *out_buf;
    size_t out_len;

    /* In-progress INCR transfer from another X11 client. */
    int in_incr;
    int in_overflow;
    uint8_t *in_buf;
    size_t in_len;
    size_t in_cap;

    /* Completed remote X11 text waiting for Blood to collect it. */
    int has_ready;
    uint8_t *ready_buf;
    size_t ready_len;
} rx_selection;

void rx_close(rx_selection *s) {
    if (!s) return;
    free(s->out_buf);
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

rx_selection *rx_open(const uint8_t *name, size_t n, uint64_t limit) {
    char text[256];
    if (n >= sizeof text || limit == 0) return NULL;
    memcpy(text, name, n);
    text[n] = 0;

    rx_selection *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->limit = (size_t)limit;

    int index = 0;
    s->x = xcb_connect(n ? text : NULL, &index);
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
    xcb_intern_atom_cookie_t c_targets = intern(s->x, "TARGETS");
    xcb_intern_atom_cookie_t c_incr = intern(s->x, "INCR");
    xcb_intern_atom_cookie_t c_props[4];
    static const char *const names[4] = {"BLOOD_RDP_0", "BLOOD_RDP_1", "BLOOD_RDP_2", "BLOOD_RDP_3"};
    for (int i = 0; i < 4; i++) c_props[i] = intern(s->x, names[i]);

    free(xcb_xfixes_query_version_reply(s->x, ver, NULL));
    s->clipboard = get_atom(s->x, c_clip);
    s->utf8_string = get_atom(s->x, c_utf8);
    s->targets = get_atom(s->x, c_targets);
    s->incr = get_atom(s->x, c_incr);
    for (int i = 0; i < 4; i++) s->props[i] = get_atom(s->x, c_props[i]);
    s->prop = s->props[0];
    if (!s->clipboard || !s->utf8_string || !s->targets || !s->incr || !s->prop) goto fail;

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

static void deliver(rx_selection *s, const uint8_t *data, size_t len) {
    uint8_t *copy = NULL;
    if (len > 0) {
        copy = malloc(len);
        if (!copy) return;
        memcpy(copy, data, len);
    }
    free(s->ready_buf);
    s->ready_buf = copy;
    s->ready_len = len;
    s->has_ready = 1;
}

static void append_incr(rx_selection *s, const uint8_t *data, size_t len) {
    if (s->in_overflow) return;
    if (len > s->limit || s->in_len > s->limit - len) {
        s->in_overflow = 1;
        return;
    }
    size_t needed = s->in_len + len;
    if (needed > s->in_cap) {
        size_t cap = s->in_cap ? s->in_cap * 2 : 4096;
        while (cap < needed) cap *= 2;
        if (cap > s->limit) cap = s->limit;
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
    uint32_t long_len = (uint32_t)(s->limit / 4 + 1);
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
        } else if (r->type == s->utf8_string && r->bytes_after == 0 && len <= s->limit) {
            deliver(s, val, len);
        }
    } else if (len == 0) {
        s->in_incr = 0;
        if (!s->in_overflow) deliver(s, s->in_buf, s->in_len);
        s->in_len = 0;
        s->in_overflow = 0;
    } else if (r->bytes_after > 0) {
        s->in_overflow = 1;
    } else {
        append_incr(s, val, len);
    }
    free(r);
}

static void handle_request(rx_selection *s, const xcb_selection_request_event_t *req) {
    xcb_selection_notify_event_t notify;
    memset(&notify, 0, sizeof notify);
    notify.response_type = XCB_SELECTION_NOTIFY;
    notify.time = req->time;
    notify.requestor = req->requestor;
    notify.selection = req->selection;
    notify.target = req->target;
    notify.property = req->property == XCB_ATOM_NONE ? req->target : req->property;

    if (req->selection != s->clipboard || !s->owning) {
        notify.property = XCB_ATOM_NONE;
    } else if (req->target == s->targets) {
        xcb_atom_t supported[2] = { s->targets, s->utf8_string };
        xcb_change_property(s->x, XCB_PROP_MODE_REPLACE, req->requestor, notify.property,
                            XCB_ATOM_ATOM, 32, 2, supported);
    } else if (req->target == s->utf8_string) {
        size_t max_bytes = (size_t)xcb_get_maximum_request_length(s->x) * 4;
        if (s->out_len + 64 <= max_bytes) {
            const uint8_t *data = s->out_buf ? s->out_buf : (const uint8_t *)"";
            xcb_change_property(s->x, XCB_PROP_MODE_REPLACE, req->requestor, notify.property,
                                s->utf8_string, 8, (uint32_t)s->out_len, data);
        } else {
            notify.property = XCB_ATOM_NONE;
        }
    } else {
        notify.property = XCB_ATOM_NONE;
    }

    xcb_send_event(s->x, 0, req->requestor, XCB_EVENT_MASK_NO_EVENT, (const char *)&notify);
}

/* Returns -1 if no new text arrived, or the byte length of the ready UTF-8 text (including 0). */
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
                s->in_incr = 0;
                s->in_len = 0;
                s->in_overflow = 0;
                s->prop = s->props[++s->turn % 4];
                xcb_convert_selection(s->x, s->win, s->clipboard, s->utf8_string, s->prop,
                                      XCB_CURRENT_TIME);
            }
        } else if (type == XCB_SELECTION_NOTIFY) {
            const xcb_selection_notify_event_t *ev = (const xcb_selection_notify_event_t *)event;
            if (ev->requestor == s->win && ev->selection == s->clipboard && ev->property == s->prop) {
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
            if (ev->selection == s->clipboard) s->owning = 0;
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

void rx_set(rx_selection *s, const uint8_t *text, size_t n) {
    if (n > s->limit) return;
    uint8_t *copy = NULL;
    if (n > 0) {
        copy = malloc(n);
        if (!copy) return;
        memcpy(copy, text, n);
    }
    free(s->out_buf);
    s->out_buf = copy;
    s->out_len = n;
    s->owning = 1;
    xcb_set_selection_owner(s->x, s->win, s->clipboard, XCB_CURRENT_TIME);
    xcb_flush(s->x);
}
