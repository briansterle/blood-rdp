/* A window over SDL 3, for one thread. A helper thread watches the session's socket and turns
 * "readable" into an SDL event, so the caller sleeps in one place and wakes for either at once. */
#include <SDL3/SDL.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

enum { EV_NONE, EV_QUIT, EV_SOCKET, EV_KEY, EV_MOVE, EV_BUTTON, EV_WHEEL, EV_FOCUS, EV_EXPOSED, EV_CLIPBOARD, EV_RESIZED, EV_WATCHED, EV_MIC };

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
     * renderer. SDL allows one at a time, and may replace the window to change to the other. */
    SDL_Renderer *renderer;
    SDL_Texture *texture;
    bool direct;
    bool stale; /* the whole picture has to be drawn again */
    int width, height; /* of the desktop, in pixels */
    SDL_Rect place;    /* where the desktop is on the surface, in pixels */
    /* Lines scaled to the width of `place`, and for each pixel there what it is made of. */
    uint32_t *lines;
    struct source *columns;
    uint32_t socket_event, raise_event, watched_event, mic_event;
    SDL_Cursor *cursor;
    SDL_Thread *watcher;
    SDL_AtomicInt wants; /* what the watcher waits for */
    int wake[2];         /* a pipe that tells it of a change */
    SDL_AtomicInt fd;    /* the session's socket */
    SDL_AtomicInt other; /* something else to wake for, once, or -1 */
    int orders;          /* where each line asks for the window to come to the front, or -1 */
    char *clip;
    size_t clip_len;
} rw_window;

enum { WANT_DATA = 1, WANT_ROOM = 2, WANT_END = 4 };

/* A pixel that lies between two others is `share` / 256 of the second one. */
struct source { int32_t first, second; uint32_t share; };

/* Where pixel `i` of `to` comes from if `from` pixels are spread over them. */
static struct source source_of(int i, int from, int to) {
    int64_t at = ((2 * (int64_t)i + 1) * from * 256 / to - 256) / 2; /* in 1/256 pixel */
    if (at < 0) at = 0;
    int32_t first = (int32_t)(at >> 8);
    return (struct source){first, first + 1 < from ? first + 1 : first, (uint32_t)(at & 255)};
}

static inline uint32_t mix(uint32_t a, uint32_t b, uint32_t share) {
    uint32_t rest = 256 - share;
    return (((a & 0xFF00FF) * rest + (b & 0xFF00FF) * share) >> 8 & 0xFF00FF) |
           (((a & 0xFF00) * rest + (b & 0xFF00) * share) >> 8 & 0xFF00);
}

/* Lets the compiler use wider registers where the processor has them. */
#if defined(__x86_64__) && defined(__linux__)
#define WIDE __attribute__((target_clones("avx2", "default")))
#else
#define WIDE
#endif

WIDE static void scale_line(uint32_t *to, const uint32_t *from, const struct source *columns, int n) {
    for (int i = 0; i < n; i++) to[i] = mix(from[columns[i].first], from[columns[i].second], columns[i].share);
}

WIDE static void mix_lines(uint32_t *to, const uint32_t *a, const uint32_t *b, uint32_t share, int n) {
    for (int i = 0; i < n; i++) to[i] = mix(a[i], b[i], share);
}

static void push(uint32_t type) {
    SDL_Event e;
    SDL_zero(e);
    e.type = type;
    SDL_PushEvent(&e);
}

static int SDLCALL watch(void *data) {
    rw_window *w = data;
    for (;;) {
        int wants = SDL_GetAtomicInt(&w->wants);
        if (wants & WANT_END) return 0;
        int other = SDL_GetAtomicInt(&w->other);
        struct pollfd p[4] = {{.fd = w->wake[0], .events = POLLIN},
                              {.fd = wants ? SDL_GetAtomicInt(&w->fd) : -1},
                              {.fd = w->orders, .events = POLLIN},
                              {.fd = other, .events = POLLIN}};
        if (wants & WANT_DATA) p[1].events |= POLLIN;
        if (wants & WANT_ROOM) p[1].events |= POLLOUT;
        if (poll(p, 4, -1) < 0) continue;
        if (p[0].revents) {
            char old[64];
            while (read(w->wake[0], old, sizeof old) > 0) {}
            continue;
        }
        if (p[2].revents) {
            char text[64];
            ssize_t n = read(w->orders, text, sizeof text);
            if (n <= 0) w->orders = -1; /* whoever gave them is gone */
            else if (memchr(text, '\n', (size_t)n)) push(w->raise_event);
        }
        if (p[3].revents && SDL_CompareAndSwapAtomicInt(&w->other, other, -1)) push(w->watched_event);
        if (!p[1].revents) continue;
        /* Quiet until the caller has looked at the socket. */
        if (!SDL_CompareAndSwapAtomicInt(&w->wants, wants, 0)) continue;
        push(w->socket_event);
    }
}

enum { MAX_TITLE = 256 };

static void copy_title(char name[MAX_TITLE], const uint8_t *title, size_t n) {
    size_t len = n < MAX_TITLE - 1 ? n : MAX_TITLE - 1;
    memcpy(name, title, len);
    name[len] = 0;
}

/* Has the watcher look again at what it should wait for. */
static void rouse(rw_window *w) {
    /* A full pipe has woken it already. */
    if (write(w->wake[1], "", 1) < 0) return;
}

static void want(rw_window *w, int wants) {
    SDL_SetAtomicInt(&w->wants, wants);
    rouse(w);
}

/* Reports once that `fd` can be read. */
void rw_watch(rw_window *w, int32_t fd) {
    if (SDL_SetAtomicInt(&w->other, fd) != fd) rouse(w);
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
    free(w->lines);
    free(w->columns);
    SDL_free(w->clip);
    free(w);
    SDL_Quit();
}

/* Puts the desktop into the middle of a surface of this size, as large as it fits. */
static bool put_in_place(rw_window *w, int width, int height) {
    bool wide = (int64_t)width * w->height > (int64_t)height * w->width; /* wider than the desktop */
    int64_t across = wide ? (int64_t)height * w->width / w->height : width;
    int64_t down = wide ? height : (int64_t)width * w->height / w->width;
    SDL_Rect r = {0, 0, across > 0 ? (int)across : 1, down > 0 ? (int)down : 1};
    r.x = (width - r.w) / 2;
    r.y = (height - r.h) / 2;
    w->place = r;
    if (r.w == w->width && r.h == w->height) return true;
    uint32_t *lines = realloc(w->lines, (size_t)r.w * 3 * sizeof *lines);
    if (lines) w->lines = lines;
    struct source *columns = realloc(w->columns, (size_t)r.w * sizeof *columns);
    if (columns) w->columns = columns;
    if (!lines || !columns) return false;
    for (int i = 0; i < r.w; i++) columns[i] = source_of(i, w->width, r.w);
    return true;
}

/* Picks the way to draw that suits the window's size now. */
static int prepare(rw_window *w) {
    const char *driver = SDL_GetCurrentVideoDriver();
    /* On X11 a surface is shared memory. Elsewhere SDL puts a texture behind it, which gains nothing. */
    bool direct = driver && !strcmp(driver, "x11");
    if (direct) {
        if (w->texture) SDL_DestroyTexture(w->texture);
        if (w->renderer) SDL_DestroyRenderer(w->renderer);
        w->texture = NULL;
        w->renderer = NULL;
        /* Without this, SDL draws the surface through OpenGL after all. */
        SDL_SetHint(SDL_HINT_FRAMEBUFFER_ACCELERATION, "0");
        SDL_Surface *s = SDL_GetWindowSurface(w->window);
        direct = s && SDL_BYTESPERPIXEL(s->format) == 4 && put_in_place(w, s->w, s->h);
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

static bool start_video(void) {
    SDL_SetHint(SDL_HINT_VIDEO_ALLOW_SCREENSAVER, "1");
    SDL_SetHint(SDL_HINT_ALLOW_ALT_TAB_WHILE_GRABBED, "0"); /* in full screen it is for the server */
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    leave_bus_alone();
    return SDL_Init(SDL_INIT_VIDEO);
}

/* The size of the main screen in pixels. Returns 0 on success. */
int32_t rw_screen_size(uint32_t *width, uint32_t *height) {
    if (!start_video()) return -1;
    const SDL_DisplayMode *mode = SDL_GetDesktopDisplayMode(SDL_GetPrimaryDisplay());
    if (!mode) return -1;
    *width = (uint32_t)((float)mode->w * mode->pixel_density + 0.5f);
    *height = (uint32_t)((float)mode->h * mode->pixel_density + 0.5f);
    return 0;
}

/* Full screen also takes the keys that the local desktop would act on, such as Alt+Tab. */
void rw_toggle_full_screen(rw_window *w) {
    bool on = !(SDL_GetWindowFlags(w->window) & SDL_WINDOW_FULLSCREEN);
    SDL_SetWindowKeyboardGrab(w->window, on);
    SDL_SetWindowFullscreen(w->window, on);
}

rw_window *rw_open(const uint8_t *title, size_t n, uint32_t width, uint32_t height, int32_t fd, int32_t orders,
                   int32_t full_screen) {
    char name[MAX_TITLE];
    copy_title(name, title, n);
    if (!start_video()) return NULL;
    rw_window *w = calloc(1, sizeof *w);
    if (!w) return NULL;
    SDL_SetAtomicInt(&w->fd, fd);
    SDL_SetAtomicInt(&w->other, -1);
    w->orders = orders;
    w->wake[0] = w->wake[1] = -1;
    w->window = SDL_CreateWindow(name, (int)width, (int)height, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (!w->window || rw_resize(w, width, height) != 0) { rw_close(w); return NULL; }
    if (full_screen) rw_toggle_full_screen(w);
    w->socket_event = SDL_RegisterEvents(4);
    w->raise_event = w->socket_event + 1;
    w->watched_event = w->socket_event + 2;
    w->mic_event = w->socket_event + 3;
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

static bool put_line(SDL_Surface *s, int x, int y, const uint32_t *from, int n) {
    uint8_t *to = (uint8_t *)s->pixels + (size_t)y * (size_t)s->pitch + (size_t)x * 4;
    if (s->format != SDL_PIXELFORMAT_XRGB8888)
        return SDL_ConvertPixels(n, 1, SDL_PIXELFORMAT_XRGB8888, from, n * 4, s->format, to, s->pitch);
    memcpy(to, from, (size_t)n * 4);
    return true;
}

/* Draws all pixels of the surface that `r` has a share in, and makes `r` the rectangle with them. */
static bool scale(rw_window *w, SDL_Surface *s, const uint32_t *pixels, SDL_Rect *r) {
    const SDL_Rect *p = &w->place;
    int left = (int)((int64_t)(r->x - 1) * p->w / w->width) - 1, right = (int)((int64_t)(r->x + r->w + 1) * p->w / w->width) + 2;
    int top = (int)((int64_t)(r->y - 1) * p->h / w->height) - 1, bottom = (int)((int64_t)(r->y + r->h + 1) * p->h / w->height) + 2;
    left = SDL_max(left, 0);
    top = SDL_max(top, 0);
    int n = SDL_min(right, p->w) - left;
    bottom = SDL_min(bottom, p->h);
    uint32_t *line[2] = {w->lines, w->lines + n}, *mixed = w->lines + 2 * n;
    int have[2] = {-1, -1}; /* which lines of the desktop these are */
    for (int y = top; y < bottom; y++) {
        struct source from = source_of(y, w->height, p->h);
        if (have[0] != from.first) {
            /* Going down, the second line is often the next first one. */
            uint32_t *other = line[0];
            line[0] = line[1];
            line[1] = other;
            int known = have[0];
            have[0] = have[1];
            have[1] = known;
        }
        int need[2] = {from.first, from.second};
        for (int i = 0; i < 2; i++) {
            if (have[i] == need[i]) continue;
            scale_line(line[i], pixels + (size_t)need[i] * (size_t)w->width, w->columns + left, n);
            have[i] = need[i];
        }
        mix_lines(mixed, line[0], line[1], from.share, n);
        if (!put_line(s, p->x + left, p->y + y, mixed, n)) return false;
    }
    *r = (SDL_Rect){p->x + left, p->y + top, n, bottom - top};
    return true;
}

/* Shows the given rectangle of `pixels`, which is the whole desktop. */
int32_t rw_show(rw_window *w, const uint32_t *pixels, size_t count, uint32_t x, uint32_t y, uint32_t width,
                uint32_t height) {
    if (count < (size_t)w->width * (size_t)w->height) return -1;
    SDL_Rect whole = {0, 0, w->width, w->height}, r = {(int)x, (int)y, (int)width, (int)height};
    if (w->stale) r = whole;
    if (!SDL_GetRectIntersection(&r, &whole, &r)) return 0;
    const uint32_t *from = pixels + (size_t)r.y * (size_t)w->width + r.x;
    bool all = w->stale;
    w->stale = false;
    if (!w->direct) {
        if (!SDL_UpdateTexture(w->texture, &r, from, w->width * 4)) return -1;
        SDL_RenderClear(w->renderer);
        SDL_RenderTexture(w->renderer, w->texture, NULL, NULL);
        return SDL_RenderPresent(w->renderer) ? 0 : -1;
    }
    SDL_Surface *s = SDL_GetWindowSurface(w->window);
    const SDL_Rect *p = &w->place;
    if (!s || s->w < p->x + p->w || s->h < p->y + p->h) { w->stale = true; return 0; } /* a resize is on its way */
    if (all) SDL_FillSurfaceRect(s, NULL, 0); /* what is beside the desktop */
    if (p->w != w->width || p->h != w->height) {
        if (!scale(w, s, pixels, &r)) return -1;
    } else {
        for (int row = 0; row < r.h; row++, from += w->width) {
            if (!put_line(s, p->x + r.x, p->y + r.y + row, from, r.w)) return -1;
        }
        r.x += p->x;
        r.y += p->y;
    }
    return (all ? SDL_UpdateWindowSurface(w->window) : SDL_UpdateWindowSurfaceRects(w->window, &r, 1)) ? 0 : -1;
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

/* Belongs to the session on another socket from now on, or to none if `fd` is negative. */
void rw_follow(rw_window *w, int32_t fd) {
    SDL_SetAtomicInt(&w->fd, fd);
    want(w, fd < 0 ? 0 : WANT_DATA);
    if (fd < 0 || !(SDL_GetWindowFlags(w->window) & SDL_WINDOW_INPUT_FOCUS)) return;
    /* The new session has not heard yet which locks are on. */
    SDL_Event e;
    SDL_zero(e);
    e.window.type = SDL_EVENT_WINDOW_FOCUS_GAINED;
    e.window.windowID = SDL_GetWindowID(w->window);
    SDL_PushEvent(&e);
}

void rw_rename(rw_window *w, const uint8_t *title, size_t n) {
    char name[MAX_TITLE];
    copy_title(name, title, n);
    SDL_SetWindowTitle(w->window, name);
}

void rw_hide(rw_window *w) { SDL_HideWindow(w->window); }

/* Call after looking at the socket, to hear about the next data, and about room to send if asked. */
void rw_listen(rw_window *w, int32_t room) { want(w, room ? WANT_DATA | WANT_ROOM : WANT_DATA); }

static int32_t clamp(float v, int limit) { return v < 0 ? 0 : v >= (float)limit ? limit - 1 : (int32_t)v; }

/* Turns a place in the window into one on the desktop. */
static void locate(rw_window *w, float x, float y, rw_event *out) {
    if (w->direct) {
        float density = SDL_GetWindowPixelDensity(w->window);
        x = (x * density - (float)w->place.x) * (float)w->width / (float)w->place.w;
        y = (y * density - (float)w->place.y) * (float)w->height / (float)w->place.h;
    } else {
        SDL_RenderCoordinatesFromWindow(w->renderer, x, y, &x, &y);
    }
    out->x = clamp(x, w->width);
    out->y = clamp(y, w->height);
}

static uint32_t locks(void) {
    SDL_Keymod m = SDL_GetModState();
    return ((m & SDL_KMOD_SCROLL) ? 1u : 0u) | ((m & SDL_KMOD_NUM) ? 2u : 0u) | ((m & SDL_KMOD_CAPS) ? 4u : 0u);
}

/* Tells which characters keys type, given as HID usages: `alone` keys without a modifier, then `shifted`
 * ones, and the rest with AltGr. Zero stands for none. Returns 0, or -1 if there is no display. */
int32_t rw_typed(const uint32_t *usages, size_t n, size_t alone, size_t shifted, uint32_t *typed, size_t cap) {
    if (cap < n || !start_video()) return -1;
    for (size_t i = 0; i < n; i++) {
        SDL_Keymod mod = i < alone ? SDL_KMOD_NONE : i < alone + shifted ? SDL_KMOD_LSHIFT : SDL_KMOD_MODE;
        SDL_Keycode key = SDL_GetKeyFromScancode((SDL_Scancode)usages[i], mod, false);
        typed[i] = key < SDLK_SCANCODE_MASK ? key : 0;
    }
    return 0;
}

/* Waits up to `timeout_ms` (-1 = forever, 0 = not at all). Returns 1 if `out` holds an event. */
int32_t rw_next(rw_window *w, int32_t timeout_ms, rw_event *out) {
    SDL_Event e;
    SDL_zerop(out);
    if (!(timeout_ms < 0 ? SDL_WaitEvent(&e) : timeout_ms == 0 ? SDL_PollEvent(&e) : SDL_WaitEventTimeout(&e, timeout_ms)))
        return 0;
    if (e.type == w->socket_event) { out->kind = EV_SOCKET; return 1; }
    if (e.type == w->watched_event) { out->kind = EV_WATCHED; return 1; }
    if (e.type == w->mic_event) { out->kind = EV_MIC; return 1; }
    if (e.type == w->raise_event) {
        if (SDL_GetWindowFlags(w->window) & SDL_WINDOW_MINIMIZED) SDL_RestoreWindow(w->window);
        SDL_RaiseWindow(w->window);
        return 1;
    }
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
        locate(w, e.motion.x, e.motion.y, out);
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
        out->kind = EV_BUTTON;
        out->code = e.button.button;
        out->down = e.button.down;
        locate(w, e.button.x, e.button.y, out);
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

enum { TEXT, PICTURE, FILES };

/* Programs here offer pictures in other formats too, but all know this one. Lists of files come in a second
 * form for the file managers that want it. */
static const char *const TYPES[][3] = {[PICTURE] = {"image/png"},
                                       [FILES] = {"text/uri-list", "x-special/gnome-copied-files", "x-special/mate-copied-files"}};

/* Fetches the clipboard's content of one kind, if it exists and fits in `limit`. Call `rw_clipboard_copy`
 * after. */
int64_t rw_clipboard_len(rw_window *w, uint32_t kind, uint64_t limit) {
    SDL_free(w->clip);
    w->clip = NULL;
    w->clip_len = 0;
    size_t len = 0;
    char *data = NULL;
    if (kind != TEXT) {
        if (SDL_HasClipboardData(TYPES[kind][0])) data = SDL_GetClipboardData(TYPES[kind][0], &len);
    } else if (SDL_HasClipboardText()) {
        data = SDL_GetClipboardText();
        if (data) len = strlen(data);
    }
    if (!data || len > (size_t)limit || (kind != TEXT && len == 0)) {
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

/* What we offer: `bytes` has `len` for the kind's first type, and then `more` for the others. */
typedef struct rw_offer { uint32_t kind; size_t len, more; uint8_t bytes[]; } rw_offer;

static const void *give(void *own, const char *type, size_t *len) {
    rw_offer *o = own;
    *len = 0;
    if (!o || !type) return NULL;
    bool first = !strcmp(type, TYPES[o->kind][0]);
    *len = first ? o->len : o->more;
    return first ? o->bytes : o->bytes + o->len;
}

static void drop(void *own) { free(own); }

void rw_set_clipboard(rw_window *w, uint32_t kind, const uint8_t *data, size_t n, const uint8_t *more, size_t m) {
    (void)w;
    if (kind != TEXT) {
        rw_offer *o = malloc(sizeof *o + n + m);
        if (!o) return;
        *o = (rw_offer){.kind = kind, .len = n, .more = m};
        memcpy(o->bytes, data, n);
        if (m > 0) memcpy(o->bytes + n, more, m);
        /* SDL drops it when something else is copied. */
        SDL_SetClipboardData(give, drop, o, (const char **)(uintptr_t)TYPES[kind], kind == FILES ? 3 : 1);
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

uint32_t rw_mic_event(rw_window *w) { return w ? w->mic_event : 0; }
