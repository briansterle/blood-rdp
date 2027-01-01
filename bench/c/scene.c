#include "scene.h"
#include <ft2build.h>
#include FT_FREETYPE_H
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef FONT
#define FONT "/usr/share/fonts/dejavu-sans-mono-fonts/DejaVuSansMono.ttf"
#endif
enum { CW = 9, CH = 18, BLOCK = 8, BITS = 24, MARK_W = BLOCK * BITS };
enum { TYPE_COLS = 72, TYPE_ROWS = 20, TYPE_X = 80, TYPE_Y = 60 };
enum { SCROLL_X = 40, SCROLL_Y = 24, SCROLL_W = 1200, SCROLL_H = 600, SCROLL_STEP = 6, DOC_LINES = 400 };
enum { DRAG_W = 480, DRAG_H = 300 };
enum { TEX_W = 1536, TEX_H = 1024, CUT = 240 };

struct Scene {
    int w, h, workload;
    uint64_t seed;
    uint8_t glyph[95][CH][CW];
    uint32_t *base, *doc, *win, *tex;
    char typed[TYPE_ROWS * TYPE_COLS];
    double *typed_at; /* due time of every typed character */
};

uint64_t rng_next(uint64_t *s) { /* splitmix64 */
    uint64_t z = (*s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}
static uint64_t hash2(uint64_t a, uint64_t b) { uint64_t s = a * 0x9E3779B97F4A7C15ull + b; return rng_next(&s); }

int scene_workload(const char *s) {
    static const char *names[] = {"idle", "typing", "scroll", "drag", "video"};
    for (int i = 0; i < WORKLOADS; i++) if (!strcmp(s, names[i])) return i;
    return -1;
}

static void die(const char *what) { fprintf(stderr, "scene: %s\n", what); exit(2); }

static void load_font(Scene *s) {
    FT_Library lib; FT_Face face;
    if (FT_Init_FreeType(&lib) || FT_New_Face(lib, FONT, 0, &face)) die("cannot load font " FONT);
    FT_Set_Pixel_Sizes(face, 0, 15);
    for (int c = 0; c < 95; c++) {
        if (FT_Load_Char(face, 32 + c, FT_LOAD_RENDER)) die("cannot draw a glyph");
        FT_GlyphSlot g = face->glyph;
        for (int y = 0; y < (int)g->bitmap.rows; y++)
            for (int x = 0; x < (int)g->bitmap.width; x++) {
                int px = x + g->bitmap_left, py = y + 14 - g->bitmap_top;
                if (px >= 0 && px < CW && py >= 0 && py < CH) s->glyph[c][py][px] = g->bitmap.buffer[y * g->bitmap.pitch + x];
            }
    }
    FT_Done_Face(face); FT_Done_FreeType(lib);
}

static uint32_t mix(uint32_t a, uint32_t b, int t) { /* t = 0..255 */
    uint32_t r = 0;
    for (int k = 0; k < 24; k += 8) { int p = a >> k & 255, q = b >> k & 255; r |= (uint32_t)(p + (q - p) * t / 255) << k; }
    return r;
}
static void fill(uint32_t *px, int stride, Rect r, uint32_t c) {
    for (int y = r.y; y < r.y + r.h; y++) for (int x = r.x; x < r.x + r.w; x++) px[y * stride + x] = c;
}
static void text(const Scene *s, uint32_t *px, int stride, int x, int y, const char *t, int len, uint32_t fg) {
    for (int i = 0; i < len; i++) {
        int c = t[i] - 32;
        if (c <= 0 || c >= 95) continue;
        for (int gy = 0; gy < CH; gy++) for (int gx = 0; gx < CW; gx++) {
            int a = s->glyph[c][gy][gx];
            if (a) { uint32_t *p = &px[(y + gy) * stride + x + i * CW + gx]; *p = mix(*p, fg, a); }
        }
    }
}

/* One line of made-up text, space padded, without an end byte. */
static void words(uint64_t seed, char *out, int len) {
    static const char *w[] = {"the", "remote", "desktop", "frame", "of", "window", "latency", "and", "server", "pointer",
        "draws", "to", "pixel", "stream", "codec", "a", "network", "input", "screen", "without", "delay", "in", "client",
        "buffer", "when", "packet", "moves", "text", "for", "update", "is", "x86", "0x1F", "{", "}", "return", "if", "==", "fn(a, b)", "// note"};
    memset(out, ' ', len);
    for (int at = (int)(rng_next(&seed) % 4) * 4;;) {
        const char *word = w[rng_next(&seed) % (sizeof w / sizeof *w)];
        int n = (int)strlen(word);
        if (at + n > len) return;
        memcpy(out + at, word, n); at += n + 1;
    }
}

static uint32_t marker_code(int n) {
    uint32_t v = (uint32_t)(n & 0x7FFF) << 8 | (((uint32_t)n * 0x9E37u) >> 8 & 0xFF);
    return v << 1 | !(__builtin_popcount(v) & 1); /* odd parity: all black and all white are both invalid */
}
static void marker(uint32_t *px, int stride, int x, int y, int n) {
    uint32_t c = marker_code(n);
    for (int b = 0; b < BITS; b++) fill(px, stride, (Rect){x + b * BLOCK, y, BLOCK, BLOCK}, c >> b & 1 ? 0xFFFFFF : 0);
}
static int marker_is(const uint32_t *px, int stride, int x, int y, int n) {
    uint32_t c = marker_code(n);
    for (int b = 0; b < BITS; b++) {
        uint32_t p = px[(y + BLOCK / 2) * stride + x + b * BLOCK + BLOCK / 2];
        int luma = ((p >> 16 & 255) * 77 + (p >> 8 & 255) * 150 + (p & 255) * 29) >> 8;
        if (c >> b & 1 ? luma < 176 : luma > 80) return 0;
    }
    return 1;
}

static Rect drag_rect(const Scene *s, int n) {
    double t = n / 60.0;
    return (Rect){s->w / 2 - 40 - DRAG_W / 2 + (int)(330 * sin(t * 1.7 + (double)(s->seed % 7))),
                  s->h / 2 - 40 - DRAG_H / 2 + (int)(150 * sin(t * 2.3)), DRAG_W, DRAG_H};
}
static int grid(Rect area, Rect m[8]) { /* four rows, two columns */
    for (int i = 0; i < 8; i++)
        m[i] = (Rect){area.x + (i % 2 ? area.w / 2 + 64 : 8), area.y + (area.h - BLOCK) * (i / 2) / 3, 0, 0};
    return 8;
}
static int markers(const Scene *s, int n, Rect m[8]) {
    Rect d;
    switch (s->workload) {
    case TYPING: m[0] = (Rect){TYPE_X + 32 + TYPE_COLS * CW, TYPE_Y + 32 + (n - 1) % (TYPE_ROWS * TYPE_COLS) / TYPE_COLS * CH, 0, 0}; return 1;
    case SCROLL: return grid((Rect){SCROLL_X, SCROLL_Y, SCROLL_W, SCROLL_H}, m);
    case DRAG: d = drag_rect(s, n); m[0] = (Rect){d.x + 8, d.y + 8, 0, 0}; return 1;
    case VIDEO: return grid((Rect){8, 8, s->w - 16, s->h - 16}, m);
    }
    return 0;
}

int scene_shows(const Scene *s, int n, const uint32_t *px, int stride) {
    Rect m[8];
    int k = markers(s, n, m), hits = 0;
    for (int i = 0; i < k; i++) hits += marker_is(px, stride, m[i].x, m[i].y, n);
    return hits == 0 ? 0 : hits == k ? 2 : 1;
}

/* Smooth noise in several sizes that repeats at the edges: stands in for natural pictures. */
static uint32_t *noise_texture(uint64_t seed) {
    uint32_t *tex = malloc(TEX_W * TEX_H * 4);
    for (int y = 0; y < TEX_H; y++) for (int x = 0; x < TEX_W; x++) {
        uint32_t out = 0;
        for (int ch = 0; ch < 3; ch++) {
            double v = 0, amp = 0.5;
            for (int cell = 256; cell >= 4; cell /= 4, amp *= 0.5) {
                int cx = x / cell, cy = y / cell, nx = TEX_W / cell, ny = TEX_H / cell;
                double fx = (double)(x % cell) / cell, fy = (double)(y % cell) / cell;
                fx = fx * fx * (3 - 2 * fx); fy = fy * fy * (3 - 2 * fy);
                #define AT(i, j) ((double)(hash2(seed + ch * 7 + cell, (uint64_t)(((j) % ny) * 4096 + (i) % nx)) & 0xFFFF) / 65535)
                v += amp * ((AT(cx, cy) * (1 - fx) + AT(cx + 1, cy) * fx) * (1 - fy) + (AT(cx, cy + 1) * (1 - fx) + AT(cx + 1, cy + 1) * fx) * fy);
            }
            out = out << 8 | (uint32_t)(30 + 200 * v);
        }
        tex[y * TEX_W + x] = out;
    }
    return tex;
}

static void text_window(const Scene *s, uint32_t *px, int stride, Rect r, uint64_t seed) {
    fill(px, stride, r, 0xF4F4F4);
    fill(px, stride, (Rect){r.x, r.y, r.w, 24}, 0x5A7FA8);
    char line[256];
    int cols = (r.w - 24) / CW;
    for (int y = r.y + 30; y + CH < r.y + r.h; y += CH) { words(seed++, line, cols); text(s, px, stride, r.x + 12, y, line, cols, 0x202020); }
}

Scene *scene_new(int w, int h, int workload, uint64_t seed) {
    if (w < 1280 || h < 720) die("the desktop must be at least 1280x720");
    Scene *s = calloc(1, sizeof *s);
    s->w = w; s->h = h; s->workload = workload; s->seed = seed;
    load_font(s);
    s->tex = noise_texture(seed);
    s->base = malloc((size_t)w * h * 4);
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) /* wallpaper: smooth and never near black */
        s->base[y * w + x] = mix(0x4080A0 + (uint32_t)(y * 60 / h), 0xB0A070, x * 255 / w);
    text_window(s, s->base, w, (Rect){180, 90, 620, 420}, hash2(seed, 1));
    text_window(s, s->base, w, (Rect){840, 160, 360, 300}, hash2(seed, 2));

    char line[256];
    int cols = (SCROLL_W - 24) / CW;
    s->doc = malloc((size_t)SCROLL_W * DOC_LINES * CH * 4);
    fill(s->doc, SCROLL_W, (Rect){0, 0, SCROLL_W, DOC_LINES * CH}, 0xF4F4F4);
    for (int i = 0; i < DOC_LINES; i++) { words(hash2(seed, 1000 + i), line, cols); text(s, s->doc, SCROLL_W, 12, i * CH, line, cols, 0x202020); }
    s->win = malloc(DRAG_W * DRAG_H * 4);
    text_window(s, s->win, DRAG_W, (Rect){0, 0, DRAG_W, DRAG_H}, hash2(seed, 3));

    int chars = TYPE_ROWS * TYPE_COLS;
    for (int r = 0; r < TYPE_ROWS; r++) words(hash2(seed, 5000 + r), s->typed + r * TYPE_COLS, TYPE_COLS);
    s->typed_at = malloc((chars + 1) * sizeof(double));
    uint64_t rng = hash2(seed, 6000);
    s->typed_at[0] = 0;
    for (int i = 1; i <= chars; i++) s->typed_at[i] = s->typed_at[i - 1] + 0.06 + (double)(rng_next(&rng) % 160) / 1000;
    return s;
}

double scene_due(const Scene *s, int n, double fps) {
    if (s->workload == IDLE) return 1e9;
    if (s->workload != TYPING) return (n - 1) / fps;
    int chars = TYPE_ROWS * TYPE_COLS; /* then it starts again with an empty window */
    return (n - 1) / chars * s->typed_at[chars] + s->typed_at[(n - 1) % chars];
}

void scene_render(const Scene *s, int n, uint32_t *px) {
    int w = s->w;
    if (n == 0 || s->workload != VIDEO) memcpy(px, s->base, (size_t)w * s->h * 4);
    if (n == 0) return;
    if (s->workload == TYPING) {
        int chars = (n - 1) % (TYPE_ROWS * TYPE_COLS) + 1, first = n - chars;
        fill(px, w, (Rect){TYPE_X, TYPE_Y, TYPE_COLS * CW + MARK_W + 48, TYPE_ROWS * CH + 44}, 0xF4F4F4);
        fill(px, w, (Rect){TYPE_X, TYPE_Y, TYPE_COLS * CW + MARK_W + 48, 24}, 0x5A7FA8);
        for (int r = 0; r * TYPE_COLS < chars; r++) {
            int len = chars - r * TYPE_COLS;
            if (len > TYPE_COLS) len = TYPE_COLS;
            text(s, px, w, TYPE_X + 16, TYPE_Y + 32 + r * CH, s->typed + r * TYPE_COLS, len, 0x202020);
            marker(px, w, TYPE_X + 32 + TYPE_COLS * CW, TYPE_Y + 32 + r * CH, first + r * TYPE_COLS + len);
            if (len < TYPE_COLS) fill(px, w, (Rect){TYPE_X + 16 + len * CW, TYPE_Y + 32 + r * CH, 2, CH}, 0x202020); /* caret */
        }
    } else if (s->workload == SCROLL) {
        int top = n * SCROLL_STEP % (DOC_LINES * CH);
        for (int y = 0; y < SCROLL_H; y++)
            memcpy(px + (SCROLL_Y + y) * w + SCROLL_X, s->doc + (top + y) % (DOC_LINES * CH) * SCROLL_W, SCROLL_W * 4);
        fill(px, w, (Rect){SCROLL_X, SCROLL_Y, SCROLL_W, BLOCK}, 0x5A7FA8);
        fill(px, w, (Rect){SCROLL_X, SCROLL_Y + SCROLL_H - BLOCK, SCROLL_W, BLOCK}, 0x5A7FA8);
    } else if (s->workload == DRAG) {
        Rect d = drag_rect(s, n);
        for (int y = 0; y < d.h; y++) memcpy(px + (d.y + y) * w + d.x, s->win + y * DRAG_W, DRAG_W * 4);
    } else if (s->workload == VIDEO) {
        int cut = n / CUT, k = n % CUT; /* a hard cut every 240 frames */
        uint64_t rng = hash2(s->seed, 9000 + cut);
        int ox = rng_next(&rng) % TEX_W, oy = rng_next(&rng) % TEX_H;
        int vx = (int)(rng_next(&rng) % 9) - 4, vy = (int)(rng_next(&rng) % 7) - 3;
        uint32_t tint = rng_next(&rng) & 0x3F3F3F;
        for (int y = 0; y < s->h; y++) {
            int ty = ((oy + k * vy + y) % TEX_H + TEX_H) % TEX_H;
            int tx = ((ox + k * vx + (int)(6 * sin(y / 40.0 + k / 9.0))) % TEX_W + TEX_W) % TEX_W;
            const uint32_t *row = s->tex + ty * TEX_W;
            for (int x = 0; x < w; x++) { px[y * w + x] = (row[tx] & 0xFEFEFE) / 2 + 0x202020 + tint; if (++tx == TEX_W) tx = 0; }
        }
        for (int i = 0; i < 6; i++) { /* six discs that move on their own */
            int r = 40 + rng_next(&rng) % 60;
            double p = rng_next(&rng) % 628 / 100.0, q = rng_next(&rng) % 628 / 100.0;
            int cx = s->w / 2 + (int)((s->w / 2 - r) * sin(p + k / 50.0)), cy = s->h / 2 + (int)((s->h / 2 - r) * sin(q + k / 37.0));
            int ox2 = rng_next(&rng) % (TEX_W - 2 * r), oy2 = rng_next(&rng) % (TEX_H - 2 * r);
            for (int y = -r; y < r; y++) for (int x = -r; x < r; x++)
                if (x * x + y * y < r * r) px[(cy + y) * w + cx + x] = s->tex[(oy2 + r + y) * TEX_W + ox2 + r + x];
        }
    }
    if (s->workload != TYPING) {
        Rect m[8];
        for (int i = markers(s, n, m); i-- > 0;) marker(px, w, m[i].x, m[i].y, n);
    }
}

int scene_damage(const Scene *s, int prev, int n, Rect out[64]) {
    int chars = TYPE_ROWS * TYPE_COLS;
    if (prev == 0 || s->workload == VIDEO || (s->workload == TYPING && (n - prev > 30 || (n - 1) / chars != (prev - 1) / chars))) {
        out[0] = (Rect){0, 0, s->w, s->h};
        return 1;
    }
    if (s->workload == SCROLL) { out[0] = (Rect){SCROLL_X, SCROLL_Y, SCROLL_W, SCROLL_H}; return 1; }
    if (s->workload == DRAG) {
        Rect a = drag_rect(s, prev), b = drag_rect(s, n);
        int x = a.x < b.x ? a.x : b.x, y = a.y < b.y ? a.y : b.y;
        out[0] = (Rect){x, y, abs(a.x - b.x) + DRAG_W, abs(a.y - b.y) + DRAG_H};
        return 1;
    }
    int k = 0;
    for (int i = prev + 1; i <= n; i++) { /* typing: the new character with its caret, and the marker */
        int at = (i - 1) % chars, r = at / TYPE_COLS, c = at % TYPE_COLS;
        out[k++] = (Rect){TYPE_X + 16 + c * CW, TYPE_Y + 32 + r * CH, 2 * CW, CH};
        out[k++] = (Rect){TYPE_X + 32 + TYPE_COLS * CW, TYPE_Y + 32 + r * CH, MARK_W, BLOCK};
    }
    return k;
}

Rect probe_window(int w, int h) { return (Rect){w - 184, h - 72, 176, 64}; }
Rect probe_box(int w, int h) { Rect r = probe_window(w, h); return (Rect){r.x + 120, r.y + 8, 48, 48}; }
