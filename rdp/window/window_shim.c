/* A window over SDL 3, for one thread. A helper thread watches the session's socket and turns
 * "readable" into an SDL event, so the caller sleeps in one place and wakes for either at once. */
#include <SDL3/SDL.h>
#include <poll.h>
#include <stdint.h>
#include <stdlib.h>

enum { EV_NONE, EV_QUIT, EV_SOCKET, EV_KEY, EV_MOVE, EV_BUTTON, EV_WHEEL, EV_FOCUS, EV_EXPOSED };

typedef struct rw_event {
    uint32_t kind;
    int32_t code; /* HID usage, SDL button or focus gained */
    int32_t down;
    int32_t x, y; /* desktop pixels, or wheel steps in 1/120 notch */
    uint32_t locks;
} rw_event;

typedef struct rw_window {
    SDL_Window *window;
    SDL_Renderer *renderer;
    SDL_Texture *texture;
    int width, height;
    uint32_t socket_event;
    SDL_Thread *watcher;
    SDL_Semaphore *rearm;
    SDL_AtomicInt stop;
    int fd;
} rw_window;

static int SDLCALL watch(void *data) {
    rw_window *w = data;
    while (!SDL_GetAtomicInt(&w->stop)) {
        struct pollfd p = {.fd = w->fd, .events = POLLIN};
        if (poll(&p, 1, 200) == 0) continue;
        SDL_Event e;
        SDL_zero(e);
        e.type = w->socket_event;
        SDL_PushEvent(&e);
        SDL_WaitSemaphore(w->rearm); /* quiet until the caller has read the socket */
    }
    return 0;
}

void rw_close(rw_window *w) {
    if (!w) return;
    SDL_SetAtomicInt(&w->stop, 1);
    if (w->rearm) SDL_SignalSemaphore(w->rearm);
    if (w->watcher) SDL_WaitThread(w->watcher, NULL);
    if (w->rearm) SDL_DestroySemaphore(w->rearm);
    if (w->texture) SDL_DestroyTexture(w->texture);
    if (w->renderer) SDL_DestroyRenderer(w->renderer);
    if (w->window) SDL_DestroyWindow(w->window);
    free(w);
    SDL_Quit();
}

/* The desktop is scaled to fit the window; `width` and `height` are its size in pixels. */
int32_t rw_resize(rw_window *w, uint32_t width, uint32_t height) {
    SDL_Texture *t = SDL_CreateTexture(w->renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING,
                                       (int)width, (int)height);
    if (!t) return -1;
    if (w->texture) SDL_DestroyTexture(w->texture);
    w->texture = t;
    w->width = (int)width;
    w->height = (int)height;
    SDL_SetTextureBlendMode(t, SDL_BLENDMODE_NONE);
    SDL_SetRenderLogicalPresentation(w->renderer, (int)width, (int)height, SDL_LOGICAL_PRESENTATION_LETTERBOX);
    return 0;
}

rw_window *rw_open(const uint8_t *title, size_t n, uint32_t width, uint32_t height, int32_t fd) {
    char name[256];
    size_t len = n < sizeof name - 1 ? n : sizeof name - 1;
    memcpy(name, title, len);
    name[len] = 0;
    SDL_SetHint(SDL_HINT_VIDEO_ALLOW_SCREENSAVER, "1");
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    if (!SDL_Init(SDL_INIT_VIDEO)) return NULL;
    rw_window *w = calloc(1, sizeof *w);
    if (!w) return NULL;
    w->fd = fd;
    w->window = SDL_CreateWindow(name, (int)width, (int)height, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    w->renderer = w->window ? SDL_CreateRenderer(w->window, NULL) : NULL;
    if (!w->renderer || rw_resize(w, width, height) != 0) { rw_close(w); return NULL; }
    SDL_SetRenderVSync(w->renderer, 0); /* show a frame when it is ready, not a refresh later */
    w->socket_event = SDL_RegisterEvents(1);
    w->rearm = SDL_CreateSemaphore(0);
    w->watcher = SDL_CreateThread(watch, "rdp-socket", w);
    if (!w->rearm || !w->watcher) { rw_close(w); return NULL; }
    return w;
}

/* `pixels` is the whole desktop; only the given rectangle is uploaded. */
int32_t rw_upload(rw_window *w, const uint32_t *pixels, size_t count, uint32_t x, uint32_t y, uint32_t width,
                  uint32_t height) {
    if ((uint64_t)x + width > (uint64_t)w->width || (uint64_t)y + height > (uint64_t)w->height ||
        count < (size_t)w->width * (size_t)w->height) return -1;
    SDL_Rect r = {(int)x, (int)y, (int)width, (int)height};
    return SDL_UpdateTexture(w->texture, &r, pixels + (size_t)y * (size_t)w->width + x, w->width * 4) ? 0 : -1;
}

void rw_present(rw_window *w) {
    SDL_RenderClear(w->renderer);
    SDL_RenderTexture(w->renderer, w->texture, NULL, NULL);
    SDL_RenderPresent(w->renderer);
}

/* Call after reading the socket, to hear about the next data. */
void rw_rearm(rw_window *w) { SDL_SignalSemaphore(w->rearm); }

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
    SDL_ConvertEventToRenderCoordinates(w->renderer, &e);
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
    case SDL_EVENT_WINDOW_EXPOSED:
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED: out->kind = EV_EXPOSED; break;
    default: out->kind = EV_NONE; break;
    }
    return 1;
}
