/* A window, or one on each monitor, over SDL 3, for one thread. A helper thread
 * watches the session's socket and turns "readable" into an SDL event, so the caller sleeps in one
 * place and wakes for either at once. */
#include <SDL3/SDL.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__APPLE__)
#include <objc/message.h>
#include <objc/runtime.h>
#endif
#if !defined(_WIN32)
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#else
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <windows.h>
#endif

enum {
    EV_NONE,
    EV_QUIT,
    EV_SOCKET,
    EV_KEY,
    EV_MOVE,
    EV_BUTTON,
    EV_WHEEL,
    EV_FOCUS,
    EV_EXPOSED,
    EV_CLIPBOARD,
    EV_RESIZED,
    EV_WATCHED,
    EV_MIC,
    EV_DISPLAYS
};

enum { MAX_PANES = 16, MAX_TITLE = 256, MONITOR_INTS = 10, PANE_INTS = 5 };

typedef struct rw_event {
    uint32_t kind;
    int32_t code; /* HID usage, SDL button, focus gained or pixels per point in percent */
    int32_t down;
    int32_t x, y; /* desktop pixels, or wheel steps in 1/120 notch */
    uint32_t locks;
} rw_event;

/* A pixel that lies between two others is `share` / 256 of the second one. */
struct source { int32_t first, second; uint32_t share; };

/* A window that shows all of the desktop, or the part of it that belongs on one monitor. */
typedef struct rw_pane {
    SDL_Window *window; /* NULL while the first pane shows everything */
    SDL_WindowID window_id;
    SDL_DisplayID display;
    SDL_Rect home; /* what this monitor shows of a desktop that spans all of them */
    /* Either the window's own surface, which shows changed pixels without touching the rest, or a
     * renderer. SDL allows one at a time, and may replace the window to change to the other. */
    SDL_Renderer *renderer;
    SDL_Texture *texture;
    bool direct;
    bool stale; /* the whole frame of this pane has to be drawn again */
    int offset_x, offset_y; /* top-left of this pane in the desktop image, in pixels */
    int width, height;      /* size of this pane in desktop pixels */
    SDL_Rect place;         /* where this pane's desktop area sits on the surface, in pixels */
    /* Lines scaled to the width of `place`, and for each pixel there what it is made of. */
    uint32_t *lines;
    struct source *columns;
} rw_pane;

typedef struct rw_window {
    rw_pane panes[MAX_PANES];
    int pane_count;
    bool full_screen;
    bool spread;             /* whether each monitor shows its own part */
    int width, height;       /* of the whole desktop, in pixels */
    int spread_w, spread_h;  /* the same for a desktop that spans all monitors */
    int framed_w, framed_h;  /* of the window outside of full screen */
    char title[MAX_TITLE];
    uint32_t socket_event, raise_event, watched_event, mic_event;
    SDL_Cursor *cursor;
    SDL_Surface *shape; /* what `cursor` is made from, in pixels of the desktop, or NULL */
    int hot_x, hot_y;
    float cursor_scale; /* of `cursor` to `shape` */
#if !defined(_WIN32)
    SDL_Thread *watcher;
    SDL_AtomicInt wants; /* what the watcher waits for */
    int wake[2];         /* a pipe that tells it of a change */
    SDL_AtomicInt fd;    /* the session's socket */
    SDL_AtomicInt other; /* something else to wake for, once, or -1 */
    int orders;          /* where each line asks for the window to come to the front, or -1 */
#else
    bool obeys;              /* whether each line on stdin asks for the window to come to the front */
    HANDLE reader;           /* the thread that waits for them */
    struct orders *orders;
#endif
    char *clip;
    size_t clip_len;
} rw_window;

enum { WANT_DATA = 1, WANT_ROOM = 2, WANT_END = 4 };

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

/* Thread-safe wakeup for platforms where Blood polls the socket instead of C (Windows). */
void rw_signal(rw_window *w) {
    if (w) push(w->socket_event);
}

static void copy_title(char name[MAX_TITLE], const uint8_t *title, size_t n) {
    size_t len = n < MAX_TITLE - 1 ? n : MAX_TITLE - 1;
    memcpy(name, title, len);
    name[len] = 0;
}

#if !defined(_WIN32)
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
#else
static void want(rw_window *w, int wants) { (void)w; (void)wants; }
void rw_watch(rw_window *w, int32_t fd) { (void)w; (void)fd; }

/* Apart from the window, which may be gone before its reader is. */
struct orders { uint32_t event; SDL_AtomicInt stop; };

static DWORD WINAPI read_orders(LPVOID data) {
    struct orders *o = data;
    char text[64];
    DWORD n = 0;
    while (ReadFile(GetStdHandle(STD_INPUT_HANDLE), text, sizeof text, &n, NULL) && n > 0) {
        if (SDL_GetAtomicInt(&o->stop)) break;
        if (memchr(text, '\n', n)) push(o->event);
    }
    return 0;
}

static void begin_orders(rw_window *w) {
    if (!w->obeys || !(w->orders = calloc(1, sizeof *w->orders))) return;
    w->orders->event = w->raise_event;
    w->reader = CreateThread(NULL, 0, read_orders, w->orders, 0, NULL);
}

static void end_orders(rw_window *w) {
    if (w->reader) {
        SDL_SetAtomicInt(&w->orders->stop, 1);
        CancelSynchronousIo(w->reader);
        /* If it still reads, it stays behind with what it needs until the program ends. */
        if (WaitForSingleObject(w->reader, 20) != WAIT_OBJECT_0) w->orders = NULL;
        CloseHandle(w->reader);
    }
    free(w->orders);
}
#endif

static void close_pane(rw_pane *p) {
    if (p->texture) SDL_DestroyTexture(p->texture);
    if (p->renderer) SDL_DestroyRenderer(p->renderer);
    if (p->window) SDL_DestroyWindow(p->window);
    free(p->lines);
    free(p->columns);
    *p = (rw_pane){.display = p->display, .home = p->home};
}

void rw_close(rw_window *w) {
    if (!w) return;
#if !defined(_WIN32)
    if (w->watcher) {
        want(w, WANT_END);
        SDL_WaitThread(w->watcher, NULL);
    }
    for (int i = 0; i < 2; i++) if (w->wake[i] >= 0) close(w->wake[i]);
#else
    end_orders(w);
#endif
    if (w->cursor) SDL_DestroyCursor(w->cursor);
    SDL_DestroySurface(w->shape);
    for (int i = 0; i < w->pane_count; i++) close_pane(&w->panes[i]);
    SDL_free(w->clip);
    free(w);
    SDL_Quit();
}

/* Puts the pane's desktop area into the middle of a surface of this size, as large as it fits. */
static bool put_in_place(rw_pane *p, int width, int height) {
    bool wide = (int64_t)width * p->height > (int64_t)height * p->width; /* wider than the desktop */
    int64_t across = wide ? (int64_t)height * p->width / p->height : width;
    int64_t down = wide ? height : (int64_t)width * p->height / p->width;
    SDL_Rect r = {0, 0, across > 0 ? (int)across : 1, down > 0 ? (int)down : 1};
    r.x = (width - r.w) / 2;
    r.y = (height - r.h) / 2;
    p->place = r;
    if (r.w == p->width && r.h == p->height) return true;
    uint32_t *lines = realloc(p->lines, (size_t)r.w * 3 * sizeof *lines);
    if (lines) p->lines = lines;
    struct source *columns = realloc(p->columns, (size_t)r.w * sizeof *columns);
    if (columns) p->columns = columns;
    if (!lines || !columns) return false;
    for (int i = 0; i < r.w; i++) columns[i] = source_of(i, p->width, r.w);
    return true;
}

/* Picks the way to draw that suits this pane's window size now. */
static int prepare_pane(rw_pane *p) {
    if (!p->window || p->width <= 0 || p->height <= 0) return 0;
    const char *driver = SDL_GetCurrentVideoDriver();
    /* On X11 a surface is shared memory. Elsewhere SDL puts a texture behind it, which gains nothing. */
    bool direct = driver && !strcmp(driver, "x11");
    if (direct) {
        if (p->texture) SDL_DestroyTexture(p->texture);
        if (p->renderer) SDL_DestroyRenderer(p->renderer);
        p->texture = NULL;
        p->renderer = NULL;
        /* Without this, SDL draws the surface through OpenGL after all. */
        SDL_SetHint(SDL_HINT_FRAMEBUFFER_ACCELERATION, "0");
        SDL_Surface *s = SDL_GetWindowSurface(p->window);
        direct = s && SDL_BYTESPERPIXEL(s->format) == 4 && put_in_place(p, s->w, s->h);
    }
    if (!direct && !p->texture) {
        SDL_DestroyWindowSurface(p->window);
        if (!p->renderer) p->renderer = SDL_CreateRenderer(p->window, NULL);
        if (!p->renderer) return -1;
        SDL_SetRenderVSync(p->renderer, 0); /* show a frame when it is ready, not a refresh later */
        p->texture = SDL_CreateTexture(p->renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, p->width,
                                       p->height);
        if (!p->texture) return -1;
        SDL_SetTextureBlendMode(p->texture, SDL_BLENDMODE_NONE);
        SDL_SetRenderLogicalPresentation(p->renderer, p->width, p->height, SDL_LOGICAL_PRESENTATION_LETTERBOX);
    }
    p->direct = direct;
    p->stale = true;
    return 0;
}

static int cover(rw_pane *p, SDL_Rect area) {
    p->offset_x = area.x;
    p->offset_y = area.y;
    p->width = area.w;
    p->height = area.h;
    if (p->texture) SDL_DestroyTexture(p->texture);
    p->texture = NULL;
    return prepare_pane(p);
}

static rw_pane *find_pane(rw_window *w, SDL_WindowID id) {
    for (int i = 0; i < w->pane_count; i++) {
        if (w->panes[i].window && w->panes[i].window_id == id) return &w->panes[i];
    }
    return &w->panes[0];
}

static bool fills_screen(SDL_Window *win) { return SDL_GetWindowFlags(win) & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_BORDERLESS); }

/* Moves a window to a monitor. Under Wayland only one in full screen can go. */
static void move_to(SDL_Window *win, SDL_DisplayID display) {
    if (SDL_GetDisplayForWindow(win) == display) return;
    SDL_SetWindowPosition(win, SDL_WINDOWPOS_CENTERED_DISPLAY(display), SDL_WINDOWPOS_CENTERED_DISPLAY(display));
    SDL_SyncWindow(win);
}

/* Makes a pane fill its monitor, or not. The only pane fills the monitor it is on. On X11 it is the window manager
 * that does so, and where there is none, the window does it by itself. */
static void fill_screen(rw_window *w, rw_pane *p, bool on) {
    SDL_Window *win = p->window;
    SDL_Rect all;
    SDL_DisplayID display = w->pane_count > 1 ? p->display : SDL_GetDisplayForWindow(win);
    if (on) move_to(win, display);
    SDL_SetWindowFullscreen(win, on);
    SDL_SyncWindow(win);
    if (on) move_to(win, display);
    if (on == fills_screen(win)) return;
    SDL_SetWindowBordered(win, !on);
    if (on && SDL_GetDisplayBounds(display, &all)) {
        SDL_SetWindowPosition(win, all.x, all.y);
        SDL_SetWindowSize(win, all.w, all.h);
    } else {
        SDL_SetWindowSize(win, w->framed_w, w->framed_h);
        SDL_SetWindowPosition(win, SDL_WINDOWPOS_CENTERED_DISPLAY(display), SDL_WINDOWPOS_CENTERED_DISPLAY(display));
    }
    SDL_SyncWindow(win);
}

static bool open_pane(rw_window *w, rw_pane *p) {
    SDL_PropertiesID props = SDL_CreateProperties();
    if (!props) return false;
    SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, w->title);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN, true);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_RESIZABLE_BOOLEAN, true);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_FULLSCREEN_BOOLEAN, w->full_screen);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_X_NUMBER, SDL_WINDOWPOS_CENTERED_DISPLAY(p->display));
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, SDL_WINDOWPOS_CENTERED_DISPLAY(p->display));
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, w->framed_w);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, w->framed_h);
    p->window = SDL_CreateWindowWithProperties(props);
    SDL_DestroyProperties(props);
    if (!p->window) return false;
    p->window_id = SDL_GetWindowID(p->window);
    fill_screen(w, p, w->full_screen);
    return true;
}

/* Opens and closes windows so that all monitors show their part, or the first pane shows everything. That one
 * has to do if the server has no desktop that spans them, or not yet. */
static int arrange(rw_window *w) {
    w->spread = w->pane_count > 1 && w->full_screen && w->width == w->spread_w && w->height == w->spread_h;
    for (int i = w->pane_count - 1; i >= 0; i--) {
        rw_pane *p = &w->panes[i];
        if (i > 0 && !w->spread) {
            close_pane(p);
            continue;
        }
        if (!p->window && !open_pane(w, p)) return -1;
        if (cover(p, w->spread ? p->home : (SDL_Rect){0, 0, w->width, w->height}) != 0) return -1;
        /* A Wayland window is only there once it shows something. */
        if (p->renderer) {
            SDL_RenderClear(p->renderer);
            SDL_RenderPresent(p->renderer);
        }
    }
    SDL_SetWindowKeyboardGrab(w->panes[0].window, w->full_screen);
    if (w->full_screen) SDL_RaiseWindow(w->panes[0].window);
    return 0;
}

/* The desktop is scaled to fit the window; `width` and `height` are its size in pixels. */
int32_t rw_resize(rw_window *w, uint32_t width, uint32_t height) {
    w->width = (int)width;
    w->height = (int)height;
    bool fits = w->width == w->spread_w && w->height == w->spread_h;
    if (w->pane_count > 1 && w->full_screen && fits != w->spread) return arrange(w);
    if (!w->spread) return cover(&w->panes[0], (SDL_Rect){0, 0, w->width, w->height});
    for (int i = 0; i < w->pane_count; i++) w->panes[i].stale = true;
    return 0;
}

/* SDL asks D-Bus for the desktop's theme. Where no session bus runs, as over ssh, that would start one,
 * with a whole desktop portal behind it, and the window would wait for them. */
static void leave_bus_alone(void) {
#if !defined(_WIN32)
    char path[256];
    const char *folder = getenv("XDG_RUNTIME_DIR");
    if (folder && snprintf(path, sizeof path, "%s/bus", folder) < (int)sizeof path && access(path, F_OK) == 0) return;
    SDL_setenv_unsafe("DBUS_SESSION_BUS_ADDRESS", "disabled:", 0); /* an address that is set already stays */
#endif
}

#if defined(__APPLE__)
/* Takes Cmd+W from SDL's menu, as it is for the server. */
static void free_cmd_w(void) {
    id (*get)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
    id (*item_at)(id, SEL, long) = (id (*)(id, SEL, long))objc_msgSend;
    long (*count)(id, SEL) = (long (*)(id, SEL))objc_msgSend;
    void (*set)(id, SEL, id) = (void (*)(id, SEL, id))objc_msgSend;
    id bar = get(get((id)objc_getClass("NSApplication"), sel_getUid("sharedApplication")), sel_getUid("mainMenu"));
    for (long i = bar ? count(bar, sel_getUid("numberOfItems")) : 0; i-- > 0;) {
        id menu = get(item_at(bar, sel_getUid("itemAtIndex:"), i), sel_getUid("submenu"));
        for (long j = menu ? count(menu, sel_getUid("numberOfItems")) : 0; j-- > 0;) {
            id item = item_at(menu, sel_getUid("itemAtIndex:"), j);
            const char *key = ((const char *(*)(id, SEL))objc_msgSend)(get(item, sel_getUid("keyEquivalent")), sel_getUid("UTF8String"));
            if (key && !strcmp(key, "w")) set(item, sel_getUid("setKeyEquivalent:"), get((id)objc_getClass("NSString"), sel_getUid("string")));
        }
    }
}
#endif

static bool start_video(void) {
    SDL_SetHint(SDL_HINT_VIDEO_ALLOW_SCREENSAVER, "1");
    SDL_SetHint(SDL_HINT_ALLOW_ALT_TAB_WHILE_GRABBED, "0"); /* in full screen it is for the server */
    SDL_SetHint(SDL_HINT_VIDEO_MINIMIZE_ON_FOCUS_LOSS, "0"); /* the other monitors stay in use */
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
#if defined(__APPLE__)
    SDL_SetHint(SDL_HINT_MAC_SCROLL_MOMENTUM, "1"); /* a flick on the trackpad rolls on, as everywhere on a Mac */
    SDL_SetHint(SDL_HINT_MAC_PRESS_AND_HOLD, "0");  /* a key held down repeats */
#endif
    leave_bus_alone();
    if (!SDL_Init(SDL_INIT_VIDEO)) return false;
#if defined(__APPLE__)
    free_cmd_w();
#endif
    return true;
}

static int32_t orientation_of(SDL_DisplayOrientation orient) {
    switch (orient) {
    case SDL_ORIENTATION_PORTRAIT: return 90;
    case SDL_ORIENTATION_LANDSCAPE_FLIPPED: return 180;
    case SDL_ORIENTATION_PORTRAIT_FLIPPED: return 270;
    default: return 0;
    }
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

/* How many pixels of the main screen are drawn for each unit in which the local desktop counts, in percent. */
uint32_t rw_density(void) {
    const SDL_DisplayMode *mode = start_video() ? SDL_GetDesktopDisplayMode(SDL_GetPrimaryDisplay()) : NULL;
    return mode && mode->pixel_density > 1.0f ? (uint32_t)(mode->pixel_density * 100.0f + 0.5f) : 100;
}

/* Writes MONITOR_INTS numbers for each monitor: its name for SDL, the left, top, width and height that it has on
 * the local desktop, its width and height in pixels, how it is turned in degrees, its scale in percent, and
 * whether it is the main one. Returns how many there are, or -1 if there is no display. */
int32_t rw_monitors(int32_t *out, size_t cap) {
    if (!start_video()) return -1;
    int count = 0;
    SDL_DisplayID *ids = SDL_GetDisplays(&count);
    if (!ids || count <= 0) {
        SDL_free(ids);
        return 0;
    }
    SDL_DisplayID primary = SDL_GetPrimaryDisplay();
    int written = 0;
    int max_count = (int)(cap / MONITOR_INTS);
    if (max_count > MAX_PANES) max_count = MAX_PANES;
    for (int i = 0; i < count && written < max_count; i++) {
        SDL_Rect bounds = {0};
        const SDL_DisplayMode *mode = SDL_GetDesktopDisplayMode(ids[i]);
        if (!mode || !SDL_GetDisplayBounds(ids[i], &bounds)) continue;
        float density = mode->pixel_density > 0.0f ? mode->pixel_density : 1.0f;
        float cscale = SDL_GetDisplayContentScale(ids[i]);
        int32_t scale = (int32_t)lroundf((cscale > 0.0f ? cscale : density) * 100.0f);
        if (scale < 100) scale = 100;
        if (scale > 500) scale = 500;
        int32_t *dst = out + written * MONITOR_INTS;
        dst[0] = (int32_t)ids[i];
        dst[1] = bounds.x;
        dst[2] = bounds.y;
        dst[3] = bounds.w;
        dst[4] = bounds.h;
        dst[5] = (int32_t)lroundf((float)mode->w * density);
        dst[6] = (int32_t)lroundf((float)mode->h * density);
        dst[7] = orientation_of(SDL_GetCurrentDisplayOrientation(ids[i]));
        dst[8] = scale;
        dst[9] = ids[i] == primary ? 1 : 0;
        written++;
    }
    SDL_free(ids);
    return written;
}

/* Full screen also takes the keys that the local desktop would act on, such as Alt+Tab. */
void rw_toggle_full_screen(rw_window *w) {
    SDL_Window *win = w->panes[0].window;
    bool on = w->full_screen = !fills_screen(win);
    fill_screen(w, &w->panes[0], on);
    if (w->pane_count > 1 && arrange(w) == 0) return;
    SDL_SetWindowKeyboardGrab(win, on);
}

static rw_window *alloc_window(const uint8_t *title, size_t n, int32_t fd, int32_t orders) {
    rw_window *w = calloc(1, sizeof *w);
    if (!w) return NULL;
    copy_title(w->title, title, n);
#if !defined(_WIN32)
    SDL_SetAtomicInt(&w->fd, fd);
    SDL_SetAtomicInt(&w->other, -1);
    w->orders = orders;
    w->wake[0] = w->wake[1] = -1;
#else
    (void)fd;
    w->obeys = orders >= 0;
#endif
    return w;
}

static rw_window *finish_window(rw_window *w) {
    w->socket_event = SDL_RegisterEvents(4);
    w->raise_event = w->socket_event + 1;
    w->watched_event = w->socket_event + 2;
    w->mic_event = w->socket_event + 3;
#if !defined(_WIN32)
    if (pipe(w->wake) != 0) { rw_close(w); return NULL; }
    for (int i = 0; i < 2; i++) {
        fcntl(w->wake[i], F_SETFL, O_NONBLOCK);
        fcntl(w->wake[i], F_SETFD, FD_CLOEXEC);
    }
    SDL_SetAtomicInt(&w->wants, WANT_DATA);
    w->watcher = SDL_CreateThread(watch, "rdp-socket", w);
    if (!w->watcher) { rw_close(w); return NULL; }
#else
    begin_orders(w);
#endif
    return w;
}

rw_window *rw_open(const uint8_t *title, size_t n, uint32_t width, uint32_t height, int32_t fd, int32_t orders,
                   bool full_screen) {
    if (!start_video()) return NULL;
    rw_window *w = alloc_window(title, n, fd, orders);
    if (!w) return NULL;
    w->framed_w = (int)width;
    w->framed_h = (int)height;
    w->pane_count = 1;
    SDL_Window *win = SDL_CreateWindow(w->title, (int)width, (int)height, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (!win) { rw_close(w); return NULL; }
    w->panes[0].window = win;
    w->panes[0].window_id = SDL_GetWindowID(win);
    w->panes[0].display = SDL_GetDisplayForWindow(win);
    if (rw_resize(w, width, height) != 0) { rw_close(w); return NULL; }
    if (full_screen) rw_toggle_full_screen(w);
    return finish_window(w);
}

/* From now on, this is where the monitors are: PANE_INTS numbers for each, which are its name for SDL and the left,
 * top, width and height of its part of a desktop of this size. The first one also shows what does not fit. */
int32_t rw_set_monitors(rw_window *w, const int32_t *layout, size_t cap, uint32_t width, uint32_t height) {
    int count = (int)(cap / PANE_INTS);
    if (count <= 0 || count > MAX_PANES) return -1;
    for (int i = 0; i < w->pane_count; i++) close_pane(&w->panes[i]);
    w->pane_count = count;
    w->spread_w = (int)width;
    w->spread_h = (int)height;
    for (int i = 0; i < count; i++) {
        const int32_t *m = layout + i * PANE_INTS;
        w->panes[i] = (rw_pane){.display = (SDL_DisplayID)m[0], .home = {m[1], m[2], m[3], m[4]}};
    }
    return arrange(w);
}

rw_window *rw_open_monitors(const uint8_t *title, size_t n, const int32_t *layout, size_t cap, uint32_t spread_w,
                            uint32_t spread_h, uint32_t width, uint32_t height, uint32_t framed_w, uint32_t framed_h,
                            int32_t fd, int32_t orders) {
    if (!start_video()) return NULL;
    rw_window *w = alloc_window(title, n, fd, orders);
    if (!w) return NULL;
    w->full_screen = true;
    w->width = (int)width;
    w->height = (int)height;
    w->framed_w = (int)framed_w;
    w->framed_h = (int)framed_h;
    if (rw_set_monitors(w, layout, cap, spread_w, spread_h) != 0) { rw_close(w); return NULL; }
    return finish_window(w);
}

static bool put_line(SDL_Surface *s, int x, int y, const uint32_t *from, int n) {
    uint8_t *to = (uint8_t *)s->pixels + (size_t)y * (size_t)s->pitch + (size_t)x * 4;
    if (s->format != SDL_PIXELFORMAT_XRGB8888)
        return SDL_ConvertPixels(n, 1, SDL_PIXELFORMAT_XRGB8888, from, n * 4, s->format, to, s->pitch);
    memcpy(to, from, (size_t)n * 4);
    return true;
}

/* Draws all pixels of the surface that `r` (in pane-local coords) has a share in, and makes `r` the surface rectangle. */
static bool scale_pane(rw_pane *p, int desktop_w, SDL_Surface *s, const uint32_t *pane_origin, SDL_Rect *r) {
    const SDL_Rect *pl = &p->place;
    int left = (int)((int64_t)(r->x - 1) * pl->w / p->width) - 1, right = (int)((int64_t)(r->x + r->w + 1) * pl->w / p->width) + 2;
    int top = (int)((int64_t)(r->y - 1) * pl->h / p->height) - 1, bottom = (int)((int64_t)(r->y + r->h + 1) * pl->h / p->height) + 2;
    left = SDL_max(left, 0);
    top = SDL_max(top, 0);
    int n = SDL_min(right, pl->w) - left;
    bottom = SDL_min(bottom, pl->h);
    if (n <= 0 || bottom <= top) { *r = (SDL_Rect){0, 0, 0, 0}; return true; }
    uint32_t *line[2] = {p->lines, p->lines + n}, *mixed = p->lines + 2 * n;
    int have[2] = {-1, -1}; /* which lines of the pane these are */
    for (int y = top; y < bottom; y++) {
        struct source from = source_of(y, p->height, pl->h);
        if (have[0] != from.first) {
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
            scale_line(line[i], pane_origin + (size_t)need[i] * (size_t)desktop_w, p->columns + left, n);
            have[i] = need[i];
        }
        mix_lines(mixed, line[0], line[1], from.share, n);
        if (!put_line(s, pl->x + left, pl->y + y, mixed, n)) return false;
    }
    *r = (SDL_Rect){pl->x + left, pl->y + top, n, bottom - top};
    return true;
}

static int32_t show_pane(rw_pane *p, const uint32_t *pixels, int desktop_w, int desktop_h, const SDL_Rect *damage) {
    if (!p->window) return 0;
    SDL_Rect whole = {0, 0, desktop_w, desktop_h};
    SDL_Rect area = {p->offset_x, p->offset_y, p->width, p->height}, r;
    if (!SDL_GetRectIntersection(&area, &whole, &area)) return 0;
    if (!SDL_GetRectIntersection(p->stale ? &area : damage, &area, &r)) return 0;
    const uint32_t *from = pixels + (size_t)r.y * (size_t)desktop_w + r.x;
    SDL_Rect local = {r.x - p->offset_x, r.y - p->offset_y, r.w, r.h};
    bool all = p->stale;
    p->stale = false;
    if (!p->direct) {
        if (!SDL_UpdateTexture(p->texture, &local, from, desktop_w * 4)) return -1;
        SDL_RenderClear(p->renderer);
        SDL_RenderTexture(p->renderer, p->texture, NULL, NULL);
        return SDL_RenderPresent(p->renderer) ? 0 : -1;
    }
    SDL_Surface *s = SDL_GetWindowSurface(p->window);
    const SDL_Rect *pl = &p->place;
    if (!s || s->w < pl->x + pl->w || s->h < pl->y + pl->h) { p->stale = true; return 0; } /* a resize is on its way */
    if (all) SDL_FillSurfaceRect(s, NULL, 0);
    if (pl->w != p->width || pl->h != p->height) {
        if (area.w != p->width || area.h != p->height) return 0; /* a resize is on its way */
        const uint32_t *origin = pixels + (size_t)p->offset_y * (size_t)desktop_w + p->offset_x;
        if (!scale_pane(p, desktop_w, s, origin, &local)) return -1;
    } else {
        for (int row = 0; row < local.h; row++, from += desktop_w) {
            if (!put_line(s, pl->x + local.x, pl->y + local.y + row, from, local.w)) return -1;
        }
        local.x += pl->x;
        local.y += pl->y;
    }
    return (all ? SDL_UpdateWindowSurface(p->window) : SDL_UpdateWindowSurfaceRects(p->window, &local, 1)) ? 0 : -1;
}

/* How large a pixel of the desktop is in the window, in the units that pointers are measured in. */
static float pointer_scale(rw_window *w) {
    const rw_pane *p = &w->panes[0];
    int across = 0, down = 0;
    if (!p->window || p->width <= 0 || p->height <= 0 || !SDL_GetWindowSize(p->window, &across, &down)) return 1.0f;
    float scale = SDL_min((float)across / (float)p->width, (float)down / (float)p->height);
    return scale > 0.0f ? scale : 1.0f;
}

/* Makes the pointer from its shape, and as large as it is on the desktop around it. */
static void make_cursor(rw_window *w, float scale) {
    SDL_Cursor *fresh = NULL;
    SDL_Surface *s = w->shape;
    if (s && scale != 1.0f) {
        int across = SDL_max((int)((float)s->w * scale + 0.5f), 1), down = SDL_max((int)((float)s->h * scale + 0.5f), 1);
        s = SDL_ScaleSurface(w->shape, across, down, SDL_SCALEMODE_LINEAR);
        /* Screens with more pixels than units can show the shape itself. */
        if (s && SDL_GetWindowPixelDensity(w->panes[0].window) > 1.0f) SDL_AddSurfaceAlternateImage(s, w->shape);
    }
    if (s) fresh = SDL_CreateColorCursor(s, SDL_min((int)((float)w->hot_x * scale), s->w - 1), SDL_min((int)((float)w->hot_y * scale), s->h - 1));
    if (s != w->shape) SDL_DestroySurface(s);
    SDL_SetCursor(fresh ? fresh : SDL_GetDefaultCursor());
    if (w->cursor) SDL_DestroyCursor(w->cursor);
    w->cursor = fresh;
    w->cursor_scale = scale;
}

/* Shows the given rectangle of `pixels`, which is the whole desktop. */
int32_t rw_show(rw_window *w, const uint32_t *pixels, size_t count, uint32_t x, uint32_t y, uint32_t width,
                uint32_t height) {
    if (count < (size_t)w->width * (size_t)w->height) return -1;
    if (w->shape && pointer_scale(w) != w->cursor_scale) make_cursor(w, pointer_scale(w));
    SDL_Rect damage = {(int)x, (int)y, (int)width, (int)height};
    for (int i = 0; i < w->pane_count; i++) {
        if (show_pane(&w->panes[i], pixels, w->width, w->height, &damage) != 0) return -1;
    }
    return 0;
}

/* Gives the pointer a shape of ARGB pixels, or the system's arrow if there are none. */
void rw_point(rw_window *w, const uint32_t *pixels, size_t count, uint32_t width, uint32_t height, uint32_t hot_x,
              uint32_t hot_y) {
    SDL_DestroySurface(w->shape);
    w->shape = NULL;
    if (width && height && count >= (size_t)width * height) {
        SDL_Surface *s = SDL_CreateSurfaceFrom((int)width, (int)height, SDL_PIXELFORMAT_ARGB8888, (void *)(uintptr_t)pixels,
                                               (int)width * 4);
        if (s) w->shape = SDL_DuplicateSurface(s);
        SDL_DestroySurface(s);
    }
    w->hot_x = (int)hot_x;
    w->hot_y = (int)hot_y;
    make_cursor(w, pointer_scale(w));
    SDL_ShowCursor();
}

void rw_hide_pointer(rw_window *w) { (void)w; SDL_HideCursor(); }

static bool any_focused(rw_window *w) {
    for (int i = 0; i < w->pane_count; i++) {
        if (w->panes[i].window && (SDL_GetWindowFlags(w->panes[i].window) & SDL_WINDOW_INPUT_FOCUS)) return true;
    }
    return false;
}

/* Belongs to the session on another socket from now on, or to none if `fd` is negative. */
void rw_follow(rw_window *w, int32_t fd) {
#if !defined(_WIN32)
    SDL_SetAtomicInt(&w->fd, fd);
#endif
    want(w, fd < 0 ? 0 : WANT_DATA);
    if (fd < 0 || !any_focused(w)) return;
    /* The new session has not heard yet which locks are on. */
    SDL_Event e;
    SDL_zero(e);
    e.window.type = SDL_EVENT_WINDOW_FOCUS_GAINED;
    e.window.windowID = w->panes[0].window_id;
    SDL_PushEvent(&e);
}

void rw_rename(rw_window *w, const uint8_t *title, size_t n) {
    copy_title(w->title, title, n);
    for (int i = 0; i < w->pane_count; i++) {
        if (w->panes[i].window) SDL_SetWindowTitle(w->panes[i].window, w->title);
    }
}

void rw_hide(rw_window *w) {
    for (int i = 0; i < w->pane_count; i++) {
        if (w->panes[i].window) SDL_HideWindow(w->panes[i].window);
    }
}

/* Call after looking at the socket, to hear about the next data, and about room to send if asked. */
void rw_listen(rw_window *w, int32_t room) { want(w, room ? WANT_DATA | WANT_ROOM : WANT_DATA); }

static int32_t clamp_i32(float v, int limit) { return v < 0 ? 0 : v >= (float)limit ? limit - 1 : (int32_t)v; }

/* Turns a place in `p` into one on the whole desktop. */
static void locate_pane(rw_window *w, rw_pane *p, float x, float y, rw_event *out) {
    if (p->direct) {
        float density = SDL_GetWindowPixelDensity(p->window);
        x = (x * density - (float)p->place.x) * (float)p->width / (float)p->place.w;
        y = (y * density - (float)p->place.y) * (float)p->height / (float)p->place.h;
    } else {
        SDL_RenderCoordinatesFromWindow(p->renderer, x, y, &x, &y);
    }
    int32_t lx = clamp_i32(x, p->width);
    int32_t ly = clamp_i32(y, p->height);
    int32_t gx = p->offset_x + lx;
    int32_t gy = p->offset_y + ly;
    if (gx < 0) gx = 0;
    if (gy < 0) gy = 0;
    if (gx >= w->width) gx = w->width - 1;
    if (gy >= w->height) gy = w->height - 1;
    out->x = gx;
    out->y = gy;
}

static uint32_t locks(void) {
    SDL_Keymod m = SDL_GetModState();
    return ((m & SDL_KMOD_SCROLL) ? 1u : 0u) | ((m & SDL_KMOD_NUM) ? 2u : 0u) | ((m & SDL_KMOD_CAPS) ? 4u : 0u);
}

/* What Windows calls the keyboard layout, or 0 where the system has other names. */
uint32_t rw_layout(void) {
#if defined(_WIN32)
    wchar_t name[KL_NAMELENGTH];
    if (GetKeyboardLayoutNameW(name)) return (uint32_t)wcstoul(name, NULL, 16);
#endif
    return 0;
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
        SDL_Window *win = w->panes[0].window;
        if (SDL_GetWindowFlags(win) & SDL_WINDOW_MINIMIZED) SDL_RestoreWindow(win);
        SDL_RaiseWindow(win);
        return 1;
    }
    switch (e.type) {
    case SDL_EVENT_QUIT:
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
        out->kind = EV_QUIT;
        break;
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP:
        out->kind = EV_KEY;
        out->code = (int32_t)e.key.scancode;
        out->down = e.key.down;
        break;
    case SDL_EVENT_MOUSE_MOTION:
        out->kind = EV_MOVE;
        locate_pane(w, find_pane(w, e.motion.windowID), e.motion.x, e.motion.y, out);
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
        out->kind = EV_BUTTON;
        out->code = e.button.button;
        out->down = e.button.down;
        locate_pane(w, find_pane(w, e.button.windowID), e.button.x, e.button.y, out);
        break;
    case SDL_EVENT_MOUSE_WHEEL: {
        /* The system has applied the direction that the user chose, such as natural scrolling. */
        out->kind = EV_WHEEL;
        out->x = (int32_t)lroundf(e.wheel.x * 120.0f);
        out->y = (int32_t)lroundf(e.wheel.y * 120.0f);
        break;
    }
    case SDL_EVENT_WINDOW_FOCUS_GAINED:
    case SDL_EVENT_WINDOW_FOCUS_LOST: {
        rw_pane *p = find_pane(w, e.window.windowID);
        bool gained = e.type == SDL_EVENT_WINDOW_FOCUS_GAINED;
        if (w->full_screen && p->window) SDL_SetWindowKeyboardGrab(p->window, gained);
        if (!gained && any_focused(w)) {
            out->kind = EV_NONE;
            break;
        }
        out->kind = EV_FOCUS;
        out->down = gained;
        out->locks = locks();
        break;
    }
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED: {
        rw_pane *p = find_pane(w, e.window.windowID);
        prepare_pane(p);
        if (w->pane_count > 1) {
            out->kind = EV_EXPOSED; /* the desktop keeps the size of all monitors */
        } else {
            int pw = 0, ph = 0;
            SDL_GetWindowSizeInPixels(p->window, &pw, &ph);
            out->kind = EV_RESIZED;
            out->x = pw;
            out->y = ph;
            out->code = (int32_t)(SDL_GetWindowPixelDensity(p->window) * 100.0f + 0.5f);
        }
        break;
    }
    case SDL_EVENT_WINDOW_EXPOSED: {
        rw_pane *p = find_pane(w, e.window.windowID);
        p->stale = true;
        out->kind = EV_EXPOSED;
        break;
    }
    case SDL_EVENT_CLIPBOARD_UPDATE:
        out->kind = e.clipboard.owner ? EV_NONE : EV_CLIPBOARD;
        break;
    case SDL_EVENT_DISPLAY_ADDED:
    case SDL_EVENT_DISPLAY_REMOVED:
    case SDL_EVENT_DISPLAY_MOVED:
    case SDL_EVENT_DISPLAY_DESKTOP_MODE_CHANGED:
    case SDL_EVENT_DISPLAY_CONTENT_SCALE_CHANGED:
    case SDL_EVENT_DISPLAY_ORIENTATION:
        out->kind = EV_DISPLAYS;
        break;
    default:
        out->kind = EV_NONE;
        break;
    }
    return 1;
}

enum { TEXT, IMAGE, FILES };

/* Programs here offer images in other formats too, but all know this one. Lists of files come in a second
 * form for the file managers that want it. */
static const char *const TYPES[][3] = {[IMAGE] = {"image/png"},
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

int32_t rw_has_focus(rw_window *w) { return any_focused(w) ? 1 : 0; }

uint32_t rw_mic_event(rw_window *w) { return w ? w->mic_event : 0; }
