/* A window over SDL 3, for one thread. A helper thread watches the session's socket and turns
 * "readable" into an SDL event, so the caller sleeps in one place and wakes for either at once. */
#include <SDL3/SDL.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

enum { EV_NONE, EV_QUIT, EV_SOCKET, EV_KEY, EV_MOVE, EV_BUTTON, EV_WHEEL, EV_FOCUS, EV_EXPOSED, EV_CLIPBOARD, EV_RESIZED };

typedef struct rw_event {
    uint32_t kind;
    int32_t code; /* HID usage, SDL button, focus gained or pixels per point in percent */
    int32_t down;
    int32_t x, y; /* desktop pixels, or wheel steps in 1/120 notch */
    uint32_t locks;
} rw_event;

typedef struct rw_window {
    SDL_Window *window;
    /* Either the window's own surface, which shows changed pixels without touching the rest, or a
     * renderer, which can scale. SDL allows one at a time. */
    SDL_Renderer *renderer;
    SDL_Texture *texture;
    bool direct;
    bool stale; /* the whole picture has to be drawn again */
    int width, height; /* of the desktop, in pixels */
    uint32_t socket_event;
    SDL_Cursor *cursor;
    SDL_Thread *watcher;
    SDL_AtomicInt wants; /* what the watcher waits for */
    int wake[2];         /* a pipe that tells it of a change */
    int fd;
    char *clip;
    size_t clip_len;
} rw_window;

enum { WANT_DATA = 1, WANT_ROOM = 2, WANT_END = 4 };

static int SDLCALL watch(void *data) {
    rw_window *w = data;
    for (;;) {
        int wants = SDL_GetAtomicInt(&w->wants);
        if (wants & WANT_END) return 0;
        struct pollfd p[2] = {{.fd = w->wake[0], .events = POLLIN}, {.fd = wants ? w->fd : -1}};
        if (wants & WANT_DATA) p[1].events |= POLLIN;
        if (wants & WANT_ROOM) p[1].events |= POLLOUT;
        if (poll(p, 2, -1) < 0) continue;
        if (p[0].revents) {
            char old[64];
            while (read(w->wake[0], old, sizeof old) > 0) {}
            continue;
        }
        /* Quiet until the caller has looked at the socket. */
        if (!SDL_CompareAndSwapAtomicInt(&w->wants, wants, 0)) continue;
        SDL_Event e;
        SDL_zero(e);
        e.type = w->socket_event;
        SDL_PushEvent(&e);
    }
}

static void want(rw_window *w, int wants) {
    SDL_SetAtomicInt(&w->wants, wants);
    /* A full pipe has woken the watcher already. */
    if (write(w->wake[1], "", 1) < 0) return;
}

void rw_close(rw_window *w) {
    if (!w) return;
    if (w->watcher) {
        want(w, WANT_END);
        SDL_WaitThread(w->watcher, NULL);
    }
    for (int i = 0; i < 2; i++) if (w->wake[i] >= 0) close(w->wake[i]);
    if (w->cursor) SDL_DestroyCursor(w->cursor);
    if (w->texture) SDL_DestroyTexture(w->texture);
    if (w->renderer) SDL_DestroyRenderer(w->renderer);
    if (w->window) SDL_DestroyWindow(w->window);
    SDL_free(w->clip);
    free(w);
    SDL_Quit();
}

/* Picks the way to draw that suits the window's size now. */
static int prepare(rw_window *w) {
    int width = 0, height = 0;
    SDL_GetWindowSizeInPixels(w->window, &width, &height);
    const char *driver = SDL_GetCurrentVideoDriver();
    /* On X11 a surface is shared memory. Elsewhere SDL puts a texture behind it, which gains nothing. */
    bool direct = driver && !strcmp(driver, "x11") && width == w->width && height == w->height;
    if (direct) {
        if (w->texture) SDL_DestroyTexture(w->texture);
        if (w->renderer) SDL_DestroyRenderer(w->renderer);
        w->texture = NULL;
        w->renderer = NULL;
        /* Without this, SDL draws the surface through OpenGL after all. */
        SDL_SetHint(SDL_HINT_FRAMEBUFFER_ACCELERATION, "0");
        SDL_Surface *s = SDL_GetWindowSurface(w->window);
        direct = s && SDL_BYTESPERPIXEL(s->format) == 4;
    }
    if (!direct && !w->texture) {
        SDL_DestroyWindowSurface(w->window);
        if (!w->renderer) w->renderer = SDL_CreateRenderer(w->window, NULL);
        if (!w->renderer) return -1;
        SDL_SetRenderVSync(w->renderer, 0); /* show a frame when it is ready, not a refresh later */
        w->texture = SDL_CreateTexture(w->renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, w->width,
                                       w->height);
        if (!w->texture) return -1;
        SDL_SetTextureBlendMode(w->texture, SDL_BLENDMODE_NONE);
        SDL_SetRenderLogicalPresentation(w->renderer, w->width, w->height, SDL_LOGICAL_PRESENTATION_LETTERBOX);
    }
    w->direct = direct;
    w->stale = true;
    return 0;
}

/* The desktop is scaled to fit the window; `width` and `height` are its size in pixels. */
int32_t rw_resize(rw_window *w, uint32_t width, uint32_t height) {
    w->width = (int)width;
    w->height = (int)height;
    if (w->texture) SDL_DestroyTexture(w->texture);
    w->texture = NULL;
    return prepare(w);
}

/* SDL asks D-Bus for the desktop's theme. Where no session bus runs, as over ssh, that would start one,
 * with a whole desktop portal behind it, and the window would wait for them. */
static void leave_bus_alone(void) {
    char path[256];
    const char *folder = getenv("XDG_RUNTIME_DIR");
    if (folder && snprintf(path, sizeof path, "%s/bus", folder) < (int)sizeof path && access(path, F_OK) == 0) return;
    SDL_setenv_unsafe("DBUS_SESSION_BUS_ADDRESS", "disabled:", 0); /* an address that is set already stays */
}

rw_window *rw_open(const uint8_t *title, size_t n, uint32_t width, uint32_t height, int32_t fd) {
    char name[256];
    size_t len = n < sizeof name - 1 ? n : sizeof name - 1;
    memcpy(name, title, len);
    name[len] = 0;
    SDL_SetHint(SDL_HINT_VIDEO_ALLOW_SCREENSAVER, "1");
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    leave_bus_alone();
    if (!SDL_Init(SDL_INIT_VIDEO)) return NULL;
    rw_window *w = calloc(1, sizeof *w);
    if (!w) return NULL;
    w->fd = fd;
    w->wake[0] = w->wake[1] = -1;
    w->window = SDL_CreateWindow(name, (int)width, (int)height, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (!w->window || rw_resize(w, width, height) != 0) { rw_close(w); return NULL; }
    w->socket_event = SDL_RegisterEvents(1);
    if (pipe(w->wake) != 0) { rw_close(w); return NULL; }
    for (int i = 0; i < 2; i++) {
        fcntl(w->wake[i], F_SETFL, O_NONBLOCK);
        fcntl(w->wake[i], F_SETFD, FD_CLOEXEC);
    }
    SDL_SetAtomicInt(&w->wants, WANT_DATA);
    w->watcher = SDL_CreateThread(watch, "rdp-socket", w);
    if (!w->watcher) { rw_close(w); return NULL; }
    return w;
}

/* Shows the given rectangle of `pixels`, which is the whole desktop. */
int32_t rw_show(rw_window *w, const uint32_t *pixels, size_t count, uint32_t x, uint32_t y, uint32_t width,
                uint32_t height) {
    if (count < (size_t)w->width * (size_t)w->height) return -1;
    SDL_Rect whole = {0, 0, w->width, w->height}, r = {(int)x, (int)y, (int)width, (int)height};
    if (w->stale) r = whole;
    if (!SDL_GetRectIntersection(&r, &whole, &r)) return 0;
    const uint32_t *from = pixels + (size_t)r.y * (size_t)w->width + r.x;
    w->stale = false;
    if (!w->direct) {
        if (!SDL_UpdateTexture(w->texture, &r, from, w->width * 4)) return -1;
        SDL_RenderClear(w->renderer);
        SDL_RenderTexture(w->renderer, w->texture, NULL, NULL);
        return SDL_RenderPresent(w->renderer) ? 0 : -1;
    }
    SDL_Surface *s = SDL_GetWindowSurface(w->window);
    if (!s || s->w < w->width || s->h < w->height) { w->stale = true; return 0; } /* a resize is on its way */
    uint8_t *to = (uint8_t *)s->pixels + (size_t)r.y * (size_t)s->pitch + (size_t)r.x * 4;
    /* Row by row: given several rows of equal pitch, SDL copies whole rows, past the rectangle's end. */
    for (int row = 0; row < r.h; row++, from += w->width, to += s->pitch) {
        if (s->format == SDL_PIXELFORMAT_XRGB8888) memcpy(to, from, (size_t)r.w * 4);
        else if (!SDL_ConvertPixels(r.w, 1, SDL_PIXELFORMAT_XRGB8888, from, w->width * 4, s->format, to, s->pitch)) return -1;
    }
    return SDL_UpdateWindowSurfaceRects(w->window, &r, 1) ? 0 : -1;
}

/* Gives the pointer a shape of ARGB pixels, or the system's arrow if there are none. */
void rw_point(rw_window *w, const uint32_t *pixels, size_t count, uint32_t width, uint32_t height, uint32_t hot_x,
              uint32_t hot_y) {
    SDL_Cursor *fresh = NULL;
    if (width && height && count >= (size_t)width * height) {
        SDL_Surface *s = SDL_CreateSurfaceFrom((int)width, (int)height, SDL_PIXELFORMAT_ARGB8888, (void *)(uintptr_t)pixels,
                                               (int)width * 4);
        if (s) fresh = SDL_CreateColorCursor(s, (int)hot_x, (int)hot_y);
        SDL_DestroySurface(s);
    }
    SDL_SetCursor(fresh ? fresh : SDL_GetDefaultCursor());
    SDL_ShowCursor();
    if (w->cursor) SDL_DestroyCursor(w->cursor);
    w->cursor = fresh;
}

void rw_hide_pointer(rw_window *w) { (void)w; SDL_HideCursor(); }

/* Call after looking at the socket, to hear about the next data, and about room to send if asked. */
void rw_listen(rw_window *w, int32_t room) { want(w, room ? WANT_DATA | WANT_ROOM : WANT_DATA); }

static int32_t clamp(float v, int limit) { return v < 0 ? 0 : v >= (float)limit ? limit - 1 : (int32_t)v; }

static uint32_t locks(void) {
    SDL_Keymod m = SDL_GetModState();
    return ((m & SDL_KMOD_SCROLL) ? 1u : 0u) | ((m & SDL_KMOD_NUM) ? 2u : 0u) | ((m & SDL_KMOD_CAPS) ? 4u : 0u);
}

/* Waits up to `timeout_ms` (-1 = forever, 0 = not at all). Returns 1 if `out` holds an event. */
int32_t rw_next(rw_window *w, int32_t timeout_ms, rw_event *out) {
    SDL_Event e;
    SDL_zerop(out);
    if (!(timeout_ms < 0 ? SDL_WaitEvent(&e) : timeout_ms == 0 ? SDL_PollEvent(&e) : SDL_WaitEventTimeout(&e, timeout_ms)))
        return 0;
    if (!w->direct) SDL_ConvertEventToRenderCoordinates(w->renderer, &e);
    if (e.type == w->socket_event) { out->kind = EV_SOCKET; return 1; }
    switch (e.type) {
    case SDL_EVENT_QUIT: out->kind = EV_QUIT; break;
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP:
        out->kind = EV_KEY;
        out->code = (int32_t)e.key.scancode;
        out->down = e.key.down;
        break;
    case SDL_EVENT_MOUSE_MOTION:
        out->kind = EV_MOVE;
        out->x = clamp(e.motion.x, w->width);
        out->y = clamp(e.motion.y, w->height);
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
        out->kind = EV_BUTTON;
        out->code = e.button.button;
        out->down = e.button.down;
        out->x = clamp(e.button.x, w->width);
        out->y = clamp(e.button.y, w->height);
        break;
    case SDL_EVENT_MOUSE_WHEEL: {
        float sign = e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -1.0f : 1.0f;
        out->kind = EV_WHEEL;
        out->x = (int32_t)(e.wheel.x * 120.0f * sign);
        out->y = (int32_t)(e.wheel.y * 120.0f * sign);
        break;
    }
    case SDL_EVENT_WINDOW_FOCUS_GAINED:
    case SDL_EVENT_WINDOW_FOCUS_LOST:
        out->kind = EV_FOCUS;
        out->down = e.type == SDL_EVENT_WINDOW_FOCUS_GAINED;
        out->locks = locks();
        break;
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED: {
        int pw = 0, ph = 0;
        prepare(w);
        SDL_GetWindowSizeInPixels(w->window, &pw, &ph);
        out->kind = EV_RESIZED;
        out->x = pw;
        out->y = ph;
        out->code = (int32_t)(SDL_GetWindowPixelDensity(w->window) * 100.0f + 0.5f);
        break;
    }
    case SDL_EVENT_WINDOW_EXPOSED: w->stale = true; out->kind = EV_EXPOSED; break;
    case SDL_EVENT_CLIPBOARD_UPDATE: out->kind = e.clipboard.owner ? EV_NONE : EV_CLIPBOARD; break;
    default: out->kind = EV_NONE; break;
    }
    return 1;
}

/* Programs here offer pictures in other formats too, but all know this one. */
static const char *const PICTURE = "image/png";

/* Fetches the clipboard's text, or its picture, if it exists and fits in `limit`. Call `rw_clipboard_copy`
 * after. */
int64_t rw_clipboard_len(rw_window *w, int32_t picture, uint64_t limit) {
    SDL_free(w->clip);
    w->clip = NULL;
    w->clip_len = 0;
    size_t len = 0;
    char *data = NULL;
    if (picture) {
        if (SDL_HasClipboardData(PICTURE)) data = SDL_GetClipboardData(PICTURE, &len);
    } else if (SDL_HasClipboardText()) {
        data = SDL_GetClipboardText();
        if (data) len = strlen(data);
    }
    if (!data || len > (size_t)limit || (picture && len == 0)) {
        SDL_free(data);
        return -1;
    }
    w->clip = data;
    w->clip_len = len;
    return (int64_t)len;
}

uint64_t rw_clipboard_copy(rw_window *w, uint8_t *out, size_t cap) {
    if (!w->clip) return 0;
    size_t n = w->clip_len < cap ? w->clip_len : cap;
    if (n > 0) memcpy(out, w->clip, n);
    SDL_free(w->clip);
    w->clip = NULL;
    w->clip_len = 0;
    return (uint64_t)n;
}

typedef struct rw_picture { size_t len; uint8_t bytes[]; } rw_picture;

static const void *give_picture(void *own, const char *type, size_t *len) {
    rw_picture *p = own;
    if (!p || !type || strcmp(type, PICTURE) != 0) { *len = 0; return NULL; }
    *len = p->len;
    return p->bytes;
}

static void drop_picture(void *own) { free(own); }

void rw_set_clipboard(rw_window *w, const uint8_t *data, size_t n, int32_t picture) {
    (void)w;
    if (picture) {
        rw_picture *p = malloc(sizeof *p + n);
        if (!p) return;
        p->len = n;
        memcpy(p->bytes, data, n);
        const char *types[] = {PICTURE};
        SDL_SetClipboardData(give_picture, drop_picture, p, types, 1); /* SDL drops it when something else is copied */
        return;
    }
    char *copy = malloc(n + 1);
    if (!copy) return;
    if (n > 0) memcpy(copy, data, n);
    copy[n] = 0;
    SDL_SetClipboardText(copy);
    free(copy);
}

int32_t rw_has_focus(rw_window *w) { return (SDL_GetWindowFlags(w->window) & SDL_WINDOW_INPUT_FOCUS) != 0; }
