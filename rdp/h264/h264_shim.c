/* H.264 with OpenH264, which is looked up when first needed, so that programs work without it. Windows has
 * an encoder and a decoder of its own for that case. Trusted native code. */
#if defined(_WIN32)
#include <windows.h>
#else
#include <dlfcn.h>
#endif
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wels/codec_api.h>
#include "mf_shim.h"

#if defined(_WIN32)
typedef HMODULE rh_lib;
static void *lib_sym(rh_lib lib, const char *name) { return (void *)(uintptr_t)GetProcAddress(lib, name); }
static void lib_close(rh_lib lib) { FreeLibrary(lib); }
#else
typedef void *rh_lib;
static void *lib_sym(rh_lib lib, const char *name) { return dlsym(lib, name); }
static void lib_close(rh_lib lib) { dlclose(lib); }
#endif

typedef struct rh_encoder {
    rh_lib library;
    ISVCEncoder *encoder;
    void (*destroy)(ISVCEncoder *);
    int width, height;
    SFrameBSInfo info;
    rh_mf_encoder *system; /* instead of all that is above */
} rh_encoder;

void rh_close(rh_encoder *e) {
    if (e->system) rh_mf_encoder_close(e->system);
    if (e->encoder) {
        (*e->encoder)->Uninitialize(e->encoder);
        e->destroy(e->encoder);
    }
    if (e->library) lib_close(e->library);
    free(e);
}

static int start(rh_encoder *e, int quantizer, int threads, bool compact) {
    int (*create)(ISVCEncoder **);
    *(void **)&create = lib_sym(e->library, "WelsCreateSVCEncoder");
    *(void **)&e->destroy = lib_sym(e->library, "WelsDestroySVCEncoder");
    if (!create || !e->destroy || create(&e->encoder) != 0) return -1;
    int quiet = WELS_LOG_QUIET;
    (*e->encoder)->SetOption(e->encoder, ENCODER_OPTION_TRACE_LEVEL, &quiet);
    SEncParamExt p;
    if ((*e->encoder)->GetDefaultParams(e->encoder, &p) != 0) return -1;
    /* The mode for screens finds what was scrolled, which can halve a frame, but takes three to nine times as long. */
    p.iUsageType = compact ? SCREEN_CONTENT_REAL_TIME : CAMERA_VIDEO_REAL_TIME;
    p.iPicWidth = e->width;
    p.iPicHeight = e->height;
    p.fMaxFrameRate = 60;
    p.iRCMode = RC_OFF_MODE; /* constant quality; the sender decides how many frames the network takes */
    p.iMaxBitrate = UNSPECIFIED_BIT_RATE;
    p.bEnableFrameSkip = false;
    p.iComplexityMode = LOW_COMPLEXITY;
    p.uiIntraPeriod = 0; /* the link loses nothing, so one key frame is enough */
    p.bEnableSceneChangeDetect = false;
    /* The mode for screens makes a key frame of a new scene all the same. The decoder of macOS fails if that one
     * comes with new ids. */
    p.eSpsPpsIdStrategy = CONSTANT_ID;
    p.bEnableBackgroundDetection = false;
    p.bEnableAdaptiveQuant = false;
    p.iSpatialLayerNum = 1;
    p.iMultipleThreadIdc = (unsigned short)threads;
    SSpatialLayerConfig *layer = &p.sSpatialLayers[0];
    layer->iVideoWidth = e->width;
    layer->iVideoHeight = e->height;
    layer->fFrameRate = 60;
    layer->iDLayerQp = quantizer;
    layer->iMaxSpatialBitrate = UNSPECIFIED_BIT_RATE;
    /* `planes` holds BT.709 in the full range. A client that is not told takes dark colors for darker ones. */
    layer->bVideoSignalTypePresent = true;
    layer->uiVideoFormat = VF_UNDEF;
    layer->bFullRange = true;
    layer->bColorDescriptionPresent = true;
    layer->uiColorPrimaries = CP_BT709;
    layer->uiTransferCharacteristics = TRC_BT709;
    layer->uiColorMatrix = CM_BT709;
    layer->sSliceArgument.uiSliceMode = threads > 1 ? SM_FIXEDSLCNUM_SLICE : SM_SINGLE_SLICE;
    layer->sSliceArgument.uiSliceNum = (unsigned)threads;
    if ((*e->encoder)->InitializeExt(e->encoder, &p) != 0) return -1;
    int format = videoFormatI420;
    return (*e->encoder)->SetOption(e->encoder, ENCODER_OPTION_DATAFORMAT, &format) == 0 ? 0 : -1;
}

/* Changes the quality from the next frame on. That needs no new key frame. */
int32_t rh_set_quantizer(rh_encoder *e, uint32_t quantizer) {
    if (e->system) return rh_mf_set_quantizer(e->system, quantizer);
    SEncParamExt p;
    if ((*e->encoder)->GetOption(e->encoder, ENCODER_OPTION_SVC_ENCODE_PARAM_EXT, &p) != 0) return -1;
    p.sSpatialLayers[0].iDLayerQp = (int)quantizer;
    return (*e->encoder)->SetOption(e->encoder, ENCODER_OPTION_SVC_ENCODE_PARAM_EXT, &p) == 0 ? 0 : -1;
}

static rh_lib open_library(void) {
#if defined(_WIN32)
    static const char *const names[] = {"openh264-8.dll", "openh264-7.dll", "openh264.dll", "openh264-2.6.0-win64.dll"}; /* as Cisco calls it */
    rh_lib library = NULL;
    /* Not from the current folder, which is where an .rdp file came from. */
    const DWORD places = LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32;
    for (size_t i = 0; i < sizeof names / sizeof *names && !library; i++) library = LoadLibraryExA(names[i], NULL, places);
    return library;
#else
    static const char *const names[] = {"libopenh264.so.8", "libopenh264.so.7", "libopenh264.so",
                                        "@rpath/libopenh264.dylib", "libopenh264.dylib"}; /* macOS */
    rh_lib library = NULL;
    for (size_t i = 0; i < sizeof names / sizeof *names && !library; i++) library = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
    return library;
#endif
}

/* NULL if there is no encoder, or if it refuses. Frames are `compact` or quickly made, where there is a choice. */
rh_encoder *rh_open(uint32_t width, uint32_t height, uint32_t quantizer, uint32_t threads, bool compact) {
    rh_encoder *e = calloc(1, sizeof *e);
    if (!e) return NULL;
    e->width = (int)width;
    e->height = (int)height;
    e->library = open_library();
    if (e->library && start(e, (int)quantizer, (int)threads, compact) == 0) return e;
    e->system = rh_mf_encoder_open(width, height, quantizer, threads);
    if (e->system) return e;
    rh_close(e);
    return NULL;
}

/* Encodes one frame: `planes` holds the luma plane, then the two chroma planes at half the size each
 * way. Returns the size of the result, which `rh_take` copies, or -1. */
int64_t rh_encode(rh_encoder *e, const uint8_t *planes, size_t count) {
    if (e->system) return rh_mf_encode(e->system, planes, count);
    size_t luma = (size_t)e->width * (size_t)e->height;
    if (count < luma + luma / 2) return -1;
    SSourcePicture frame = {0};
    frame.iColorFormat = videoFormatI420;
    frame.iPicWidth = e->width;
    frame.iPicHeight = e->height;
    frame.iStride[0] = e->width;
    frame.iStride[1] = frame.iStride[2] = e->width / 2;
    frame.pData[0] = (unsigned char *)planes;
    frame.pData[1] = frame.pData[0] + luma;
    frame.pData[2] = frame.pData[1] + luma / 4;
    memset(&e->info, 0, sizeof e->info);
    if ((*e->encoder)->EncodeFrame(e->encoder, &frame, &e->info) != 0) return -1;
    return e->info.eFrameType == videoFrameTypeSkip ? 0 : e->info.iFrameSizeInBytes;
}

/* Copies the last result. The layers lie one after another, each with its own start codes. */
int32_t rh_take(rh_encoder *e, uint8_t *out, size_t count) {
    if (e->system) return rh_mf_take(e->system, out, count);
    size_t at = 0;
    for (int i = 0; i < e->info.iLayerNum; i++) {
        const SLayerBSInfo *layer = &e->info.sLayerInfo[i];
        size_t size = 0;
        for (int n = 0; n < layer->iNalCount; n++) size += (size_t)layer->pNalLengthInByte[n];
        if (size > count - at) return -1;
        memcpy(out + at, layer->pBsBuf, size);
        at += size;
    }
    return at == count ? 0 : -1;
}

/* Decoders, one for each stream that is open. */
enum { STREAMS = 16 };
typedef struct rh_decoders {
    rh_lib library; /* or else the decoders are the system's */
    long (*create)(ISVCDecoder **);
    void (*destroy)(ISVCDecoder *);
    struct { uint32_t id; ISVCDecoder *decoder; rh_mf_decoder *system; } stream[STREAMS];
} rh_decoders;

static void end_stream(rh_decoders *d, int i) {
    if (d->stream[i].system) rh_mf_decoder_close(d->stream[i].system);
    d->stream[i].system = NULL;
    if (!d->stream[i].decoder) return;
    (*d->stream[i].decoder)->Uninitialize(d->stream[i].decoder);
    d->destroy(d->stream[i].decoder);
    d->stream[i].decoder = NULL;
}

/* NULL if there is no decoder. */
rh_decoders *rh_decoders_open(void) {
    rh_decoders *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    d->library = open_library();
    if (d->library) {
        *(void **)&d->create = lib_sym(d->library, "WelsCreateDecoder");
        *(void **)&d->destroy = lib_sym(d->library, "WelsDestroyDecoder");
    }
    if (d->create && d->destroy) return d;
    if (d->library) lib_close(d->library);
    d->library = NULL;
    rh_mf_decoder *trial = rh_mf_decoder_open();
    if (trial) { rh_mf_decoder_close(trial); return d; }
    free(d);
    return NULL;
}

void rh_decoders_close(rh_decoders *d) {
    for (int i = 0; i < STREAMS; i++) end_stream(d, i);
    if (d->library) lib_close(d->library);
    free(d);
}

void rh_forget(rh_decoders *d, uint32_t id) {
    for (int i = 0; i < STREAMS; i++) if (d->stream[i].id == id) end_stream(d, i);
}

/* The place of stream `id`, which begins if it is new, or -1. */
static int find_stream(rh_decoders *d, uint32_t id) {
    int spare = -1;
    for (int i = 0; i < STREAMS; i++) {
        if (!d->stream[i].decoder && !d->stream[i].system) spare = i;
        else if (d->stream[i].id == id) return i;
    }
    if (spare < 0) return -1;
    if (!d->library) {
        d->stream[spare].id = id;
        d->stream[spare].system = rh_mf_decoder_open();
        return d->stream[spare].system ? spare : -1;
    }
    if (d->create(&d->stream[spare].decoder) != 0) return -1;
    ISVCDecoder *fresh = d->stream[spare].decoder;
    SDecodingParam p = {0};
    p.eEcActiveIdc = ERROR_CON_DISABLE;
    p.sVideoProperty.eVideoBsType = VIDEO_BITSTREAM_AVC;
    int quiet = WELS_LOG_QUIET;
    (*fresh)->SetOption(fresh, DECODER_OPTION_TRACE_LEVEL, &quiet);
    d->stream[spare].id = id;
    if ((*fresh)->Initialize(fresh, &p) == 0) return spare;
    end_stream(d, spare);
    return -1;
}

/* Begins stream `id` if it is new. Returns 1 if it can then be decoded at the same time as others, 0 if not, or -1 if
 * there is no room for it. */
int32_t rh_prepare(rh_decoders *d, uint32_t id) {
    int at = find_stream(d, id);
    return at < 0 ? -1 : d->stream[at].decoder != NULL;
}

/* Returns 1 and the next frame of stream `id`, which stays until the next call, 0 if the stream needs more
 * data first, or -1 if it is broken. */
static int32_t next_frame(rh_decoders *d, uint32_t id, const uint8_t *data, size_t size, rh_frame *frame) {
    int at = size > INT32_MAX ? -1 : find_stream(d, id);
    if (at < 0) return -1;
    if (d->stream[at].system) return rh_mf_decode(d->stream[at].system, data, size, frame);
    ISVCDecoder *decoder = d->stream[at].decoder;
    unsigned char *from[3] = {0};
    SBufferInfo info = {0};
    if ((*decoder)->DecodeFrameNoDelay(decoder, data, (int)size, from, &info) != 0) return -1;
    /* OpenH264 keeps frames back that could have to be shown in another order. In RDP that is never so. */
    int held = 0;
    while ((*decoder)->GetOption(decoder, DECODER_OPTION_NUM_OF_FRAMES_REMAINING_IN_BUFFER, &held) == 0 && held > 0) {
        unsigned char *later[3] = {0};
        SBufferInfo more = {0};
        if ((*decoder)->FlushFrame(decoder, later, &more) != 0 || more.iBufferStatus != 1) break;
        memcpy(from, later, sizeof from);
        info = more;
    }
    if (info.iBufferStatus != 1) return 0;
    const SSysMEMBuffer *m = &info.UsrData.sSystemBuffer;
    if (m->iFormat != videoFormatI420 || m->iWidth <= 0 || m->iHeight <= 0) return -1;
    *frame = (rh_frame){{from[0], from[1], from[2]}, (uint32_t)m->iStride[0], (uint32_t)m->iStride[1], (uint32_t)m->iWidth, (uint32_t)m->iHeight};
    return 1;
}

static inline uint32_t clamp_u8(int32_t v) {
    v = (v + 128) >> 8;
    return (uint32_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

/* Lets the compiler use wider registers where the processor has them. */
#if defined(__x86_64__) && defined(__linux__)
#define WIDE __attribute__((target_clones("avx2", "default"), optimize("O3")))
#else
#define WIDE
#endif

WIDE static void draw_luma(const uint32_t *restrict from, uint8_t *restrict to, size_t width) {
    for (size_t x = 0; x < width; x++) {
        uint32_t p = from[x];
        to[x] = (uint8_t)((54 * (p >> 16 & 255) + 183 * (p >> 8 & 255) + 19 * (p & 255) + 128) >> 8);
    }
}

/* Rounding can lead one past the largest value. */
static inline uint8_t in_byte(int32_t v) { return (uint8_t)(v > 255 ? 255 : v); }

/* One chroma sample for each square of four pixels from two rows. */
WIDE static void draw_chroma(const uint32_t *restrict above, const uint32_t *restrict below, uint8_t *restrict u,
                             uint8_t *restrict v, size_t pairs) {
    for (size_t i = 0; i < pairs; i++) {
        uint32_t a = above[2 * i], b = above[2 * i + 1], c = below[2 * i], d = below[2 * i + 1];
        int32_t red = (int32_t)(((a >> 16 & 255) + (b >> 16 & 255) + (c >> 16 & 255) + (d >> 16 & 255) + 2) >> 2);
        int32_t green = (int32_t)(((a >> 8 & 255) + (b >> 8 & 255) + (c >> 8 & 255) + (d >> 8 & 255) + 2) >> 2);
        int32_t blue = (int32_t)(((a & 255) + (b & 255) + (c & 255) + (d & 255) + 2) >> 2);
        u[i] = in_byte(((-29 * red - 99 * green + 128 * blue + 128) >> 8) + 128);
        v[i] = in_byte(((128 * red - 116 * green - 12 * blue + 128) >> 8) + 128);
    }
}

/* Converts `area` of ARGB pixels (0xFFRRGGBB) into I420 `planes` using full-range BT.709.
 * `ax` and `ay` must be even. */
void rh_draw_planes(uint8_t *planes, size_t plane_bytes, uint32_t pw, uint32_t ph,
                    const uint32_t *pixels, size_t pixel_count, uint32_t img_w, uint32_t img_h,
                    uint32_t ax, uint32_t ay, uint32_t aw, uint32_t ah) {
    if (aw == 0 || ah == 0 || (ax & 1u) || (ay & 1u) || (pw & 1u) || (ph & 1u)) return;
    if ((uint64_t)ax + aw > img_w || (uint64_t)ay + ah > img_h) return;
    if (img_w > pw || img_h > ph) return;
    size_t luma = (size_t)pw * ph, half = pw / 2;
    if (plane_bytes < luma + luma / 2 || pixel_count < (size_t)img_w * img_h) return;
    for (uint32_t y = ay; y < ay + ah; y += 2) {
        const uint32_t *above = pixels + (size_t)y * img_w + ax;
        /* The last row and column of an odd size count twice. */
        const uint32_t *below = y + 1 < img_h ? above + img_w : above;
        draw_luma(above, planes + (size_t)y * pw + ax, aw);
        if (y + 1 < ay + ah) draw_luma(below, planes + (size_t)(y + 1) * pw + ax, aw);
        uint8_t *u = planes + luma + (size_t)(y / 2) * half + ax / 2, *v = u + luma / 4;
        draw_chroma(above, below, u, v, aw / 2);
        if (aw & 1u) {
            uint32_t up[2] = {above[aw - 1], above[aw - 1]}, down[2] = {below[aw - 1], below[aw - 1]};
            draw_chroma(up, down, u + aw / 2, v + aw / 2, 1);
        }
    }
}

/* Draws `pairs` times two pixels of one row. Every two share their chroma. */
WIDE static void show_row(const uint8_t *restrict luma, const uint8_t *restrict u, const uint8_t *restrict v,
                          uint32_t *restrict to, size_t pairs) {
    for (size_t i = 0; i < pairs; i++) {
        int32_t b = (int32_t)u[i] - 128, r = (int32_t)v[i] - 128;
        int32_t red = 403 * r, green = -48 * b - 120 * r, blue = 475 * b;
        int32_t one = (int32_t)luma[2 * i] << 8, two = (int32_t)luma[2 * i + 1] << 8;
        to[2 * i] = 0xFF000000u | clamp_u8(one + red) << 16 | clamp_u8(one + green) << 8 | clamp_u8(one + blue);
        to[2 * i + 1] = 0xFF000000u | clamp_u8(two + red) << 16 | clamp_u8(two + green) << 8 | clamp_u8(two + blue);
    }
}

/* Converts `area` from strided I420 planes directly into ARGB pixels. */
static void show_strided(const uint8_t *y_plane, size_t y_stride,
                         const uint8_t *u_plane, const uint8_t *v_plane, size_t uv_stride,
                         uint32_t max_w, uint32_t max_h,
                         uint32_t *pixels, size_t pixel_count, uint32_t img_w, uint32_t img_h,
                         uint32_t ax, uint32_t ay, uint32_t aw, uint32_t ah) {
    if (aw == 0 || ah == 0) return;
    if ((uint64_t)ax + aw > img_w || (uint64_t)ay + ah > img_h) return;
    if ((uint64_t)ax + aw > max_w || (uint64_t)ay + ah > max_h) return;
    if (pixel_count < (size_t)img_w * img_h) return;
    uint32_t end = ax + aw, first = ax + (ax & 1u); /* the first even column */
    size_t pairs = (end - first) / 2;
    for (uint32_t y = ay; y < ay + ah; y++) {
        const uint8_t *luma = y_plane + (size_t)y * y_stride;
        const uint8_t *u = u_plane + (size_t)(y / 2) * uv_stride, *v = v_plane + (size_t)(y / 2) * uv_stride;
        uint32_t *to = pixels + (size_t)y * img_w;
        show_row(luma + first, u + first / 2, v + first / 2, to + first, pairs);
        /* A pixel without its neighbor, at either end. */
        uint32_t lone[2] = {ax, end - 1};
        bool is_lone[2] = {(ax & 1u) != 0, (end & 1u) != 0 && end > first};
        for (int i = 0; i < 2; i++) {
            if (!is_lone[i]) continue;
            uint8_t twice[2] = {luma[lone[i]], luma[lone[i]]};
            uint32_t shown[2];
            show_row(twice, u + lone[i] / 2, v + lone[i] / 2, shown, 1);
            to[lone[i]] = shown[0];
        }
    }
}

/* Converts `area` of I420 `planes` back to ARGB pixels (0xFFRRGGBB), sharing chroma per 2x2 block. */
void rh_show_planes(const uint8_t *planes, size_t plane_bytes, uint32_t pw, uint32_t ph,
                    uint32_t *pixels, size_t pixel_count, uint32_t img_w, uint32_t img_h,
                    uint32_t ax, uint32_t ay, uint32_t aw, uint32_t ah) {
    size_t luma = (size_t)pw * ph;
    size_t cs = luma / 4;
    if (plane_bytes < luma + 2 * cs) return;
    show_strided(planes, pw, planes + luma, planes + luma + cs, pw / 2, pw, ph,
                 pixels, pixel_count, img_w, img_h, ax, ay, aw, ah);
}

/* Decodes directly into ARGB `pixels` for the packed `(x, y, w, h)` rects in `rects`, skipping the
 * intermediate full-frame plane copy. Returns 1 if a frame was drawn, 0 if more data is needed, -1 on error. */
int32_t rh_decode_show(rh_decoders *d, uint32_t id, const uint8_t *data, size_t size,
                       uint32_t *pixels, size_t pixel_count, uint32_t img_w, uint32_t img_h,
                       const uint32_t *rects, size_t rect_words) {
    if (pixel_count < (size_t)img_w * img_h) return -1;
    rh_frame p;
    int32_t got = next_frame(d, id, data, size, &p);
    if (got != 1) return got;
    for (size_t i = 0; i + 4 <= rect_words; i += 4) {
        show_strided(p.plane[0], p.stride, p.plane[1], p.plane[2], p.half_stride, p.width, p.height,
                     pixels, pixel_count, img_w, img_h,
                     rects[i], rects[i + 1], rects[i + 2], rects[i + 3]);
    }
    return 1;
}

/* Decodes the next frame of stream `id` into planes of `width` by `height` pixels, laid out as for
 * `rh_encode`. Parts the frame does not cover stay as they are. Returns 1 if there was a frame, 0
 * if the stream needs more data first, -1 if it is broken. */
int32_t rh_decode(rh_decoders *d, uint32_t id, const uint8_t *data, size_t size, uint8_t *planes, size_t count,
                  uint32_t width, uint32_t height) {
    size_t luma = (size_t)width * height;
    if (count < luma + luma / 2) return -1;
    rh_frame p;
    int32_t got = next_frame(d, id, data, size, &p);
    if (got != 1) return got;
    uint8_t *to = planes;
    for (int plane = 0; plane < 3; plane++) {
        size_t across = plane ? width / 2 : width, down = plane ? height / 2 : height;
        size_t have_across = plane ? p.width / 2 : p.width, have_down = plane ? p.height / 2 : p.height;
        size_t line = have_across < across ? have_across : across;
        for (size_t y = 0; y < down && y < have_down; y++) memcpy(to + y * across, p.plane[plane] + y * (size_t)(plane ? p.half_stride : p.stride), line);
        to += across * down;
    }
    return 1;
}
