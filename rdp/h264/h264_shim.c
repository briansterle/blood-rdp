/* H.264 with OpenH264, which is looked up when first needed, so that programs work without it.
 * Trusted native code. */
#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wels/codec_api.h>

typedef struct rh_encoder {
    void *library;
    ISVCEncoder *encoder;
    void (*destroy)(ISVCEncoder *);
    int width, height;
    SFrameBSInfo info;
} rh_encoder;

void rh_close(rh_encoder *e) {
    if (e->encoder) {
        (*e->encoder)->Uninitialize(e->encoder);
        e->destroy(e->encoder);
    }
    if (e->library) dlclose(e->library);
    free(e);
}

static int start(rh_encoder *e, int quantizer, int threads) {
    int (*create)(ISVCEncoder **);
    *(void **)&create = dlsym(e->library, "WelsCreateSVCEncoder");
    *(void **)&e->destroy = dlsym(e->library, "WelsDestroySVCEncoder");
    if (!create || !e->destroy || create(&e->encoder) != 0) return -1;
    int quiet = WELS_LOG_QUIET;
    (*e->encoder)->SetOption(e->encoder, ENCODER_OPTION_TRACE_LEVEL, &quiet);
    SEncParamExt p;
    if ((*e->encoder)->GetDefaultParams(e->encoder, &p) != 0) return -1;
    p.iUsageType = SCREEN_CONTENT_REAL_TIME;
    p.iPicWidth = e->width;
    p.iPicHeight = e->height;
    p.fMaxFrameRate = 60;
    p.iRCMode = RC_OFF_MODE; /* constant quality; the sender decides how many frames the network takes */
    p.iMaxBitrate = UNSPECIFIED_BIT_RATE;
    p.bEnableFrameSkip = false;
    p.iComplexityMode = LOW_COMPLEXITY;
    p.uiIntraPeriod = 0; /* the link loses nothing, so one key frame is enough */
    p.bEnableSceneChangeDetect = false;
    p.iSpatialLayerNum = 1;
    p.iMultipleThreadIdc = (unsigned short)threads;
    SSpatialLayerConfig *layer = &p.sSpatialLayers[0];
    layer->iVideoWidth = e->width;
    layer->iVideoHeight = e->height;
    layer->fFrameRate = 60;
    layer->iDLayerQp = quantizer;
    layer->iMaxSpatialBitrate = UNSPECIFIED_BIT_RATE;
    layer->sSliceArgument.uiSliceMode = threads > 1 ? SM_FIXEDSLCNUM_SLICE : SM_SINGLE_SLICE;
    layer->sSliceArgument.uiSliceNum = (unsigned)threads;
    if ((*e->encoder)->InitializeExt(e->encoder, &p) != 0) return -1;
    int format = videoFormatI420;
    return (*e->encoder)->SetOption(e->encoder, ENCODER_OPTION_DATAFORMAT, &format) == 0 ? 0 : -1;
}

/* Changes the quality from the next picture on. That needs no new key frame. */
int32_t rh_set_quantizer(rh_encoder *e, uint32_t quantizer) {
    SEncParamExt p;
    if ((*e->encoder)->GetOption(e->encoder, ENCODER_OPTION_SVC_ENCODE_PARAM_EXT, &p) != 0) return -1;
    p.sSpatialLayers[0].iDLayerQp = (int)quantizer;
    return (*e->encoder)->SetOption(e->encoder, ENCODER_OPTION_SVC_ENCODE_PARAM_EXT, &p) == 0 ? 0 : -1;
}

static void *open_library(void) {
    static const char *const names[] = {"libopenh264.so.8", "libopenh264.so.7", "libopenh264.so", "libopenh264.dylib"};
    void *library = NULL;
    for (size_t i = 0; i < sizeof names / sizeof *names && !library; i++) library = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
    return library;
}

/* NULL if the library is missing or refuses. */
rh_encoder *rh_open(uint32_t width, uint32_t height, uint32_t quantizer, uint32_t threads) {
    rh_encoder *e = calloc(1, sizeof *e);
    if (!e) return NULL;
    e->width = (int)width;
    e->height = (int)height;
    e->library = open_library();
    if (!e->library || start(e, (int)quantizer, (int)threads) != 0) { rh_close(e); return NULL; }
    return e;
}

/* Encodes one picture: `planes` holds the luma plane, then the two chroma planes at half the size each
 * way. Returns the size of the result, which `rh_take` copies, or -1. */
int64_t rh_encode(rh_encoder *e, const uint8_t *planes, size_t count) {
    size_t luma = (size_t)e->width * (size_t)e->height;
    if (count < luma + luma / 2) return -1;
    SSourcePicture picture = {0};
    picture.iColorFormat = videoFormatI420;
    picture.iPicWidth = e->width;
    picture.iPicHeight = e->height;
    picture.iStride[0] = e->width;
    picture.iStride[1] = picture.iStride[2] = e->width / 2;
    picture.pData[0] = (unsigned char *)planes;
    picture.pData[1] = picture.pData[0] + luma;
    picture.pData[2] = picture.pData[1] + luma / 4;
    memset(&e->info, 0, sizeof e->info);
    if ((*e->encoder)->EncodeFrame(e->encoder, &picture, &e->info) != 0) return -1;
    return e->info.eFrameType == videoFrameTypeSkip ? 0 : e->info.iFrameSizeInBytes;
}

/* Copies the last result. The layers lie one after another, each with its own start codes. */
int32_t rh_take(rh_encoder *e, uint8_t *out, size_t count) {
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
    void *library;
    long (*create)(ISVCDecoder **);
    void (*destroy)(ISVCDecoder *);
    struct { uint32_t id; ISVCDecoder *decoder; } stream[STREAMS];
} rh_decoders;

static void end_stream(rh_decoders *d, int i) {
    if (!d->stream[i].decoder) return;
    (*d->stream[i].decoder)->Uninitialize(d->stream[i].decoder);
    d->destroy(d->stream[i].decoder);
    d->stream[i].decoder = NULL;
}

/* NULL if the library is missing. */
rh_decoders *rh_decoders_open(void) {
    rh_decoders *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    d->library = open_library();
    if (d->library) {
        *(void **)&d->create = dlsym(d->library, "WelsCreateDecoder");
        *(void **)&d->destroy = dlsym(d->library, "WelsDestroyDecoder");
    }
    if (d->create && d->destroy) return d;
    if (d->library) dlclose(d->library);
    free(d);
    return NULL;
}

void rh_decoders_close(rh_decoders *d) {
    for (int i = 0; i < STREAMS; i++) end_stream(d, i);
    dlclose(d->library);
    free(d);
}

void rh_forget(rh_decoders *d, uint32_t id) {
    for (int i = 0; i < STREAMS; i++) if (d->stream[i].id == id) end_stream(d, i);
}

static ISVCDecoder *find_stream(rh_decoders *d, uint32_t id) {
    int spare = -1;
    for (int i = 0; i < STREAMS; i++) {
        if (!d->stream[i].decoder) spare = i;
        else if (d->stream[i].id == id) return d->stream[i].decoder;
    }
    if (spare < 0 || d->create(&d->stream[spare].decoder) != 0) return NULL;
    ISVCDecoder *fresh = d->stream[spare].decoder;
    SDecodingParam p = {0};
    p.eEcActiveIdc = ERROR_CON_DISABLE;
    p.sVideoProperty.eVideoBsType = VIDEO_BITSTREAM_AVC;
    int quiet = WELS_LOG_QUIET;
    (*fresh)->SetOption(fresh, DECODER_OPTION_TRACE_LEVEL, &quiet);
    d->stream[spare].id = id;
    if ((*fresh)->Initialize(fresh, &p) == 0) return fresh;
    end_stream(d, spare);
    return NULL;
}

static inline uint32_t clamp_u8(int32_t v) {
    v >>= 8;
    return (uint32_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

/* Converts `area` of ARGB pixels (0xFFRRGGBB) into I420 `planes` using full-range BT.709.
 * `ax` and `ay` must be even. Processes 2x2 blocks in one pass so each pixel is read once. */
void rh_draw_planes(uint8_t *planes, size_t plane_bytes, uint32_t pw, uint32_t ph,
                    const uint32_t *pixels, size_t pixel_count, uint32_t img_w, uint32_t img_h,
                    uint32_t ax, uint32_t ay, uint32_t aw, uint32_t ah) {
    if (aw == 0 || ah == 0 || (ax & 1u) || (ay & 1u)) return;
    if ((uint64_t)ax + aw > img_w || (uint64_t)ay + ah > img_h) return;
    if (img_w > pw || img_h > ph) return;
    size_t luma = (size_t)pw * ph;
    size_t cs = luma / 4;
    if (plane_bytes < luma + 2 * cs || pixel_count < (size_t)img_w * img_h) return;
    size_t half = pw / 2;
    for (uint32_t row = 0; row < (ah + 1) / 2; row++) {
        uint32_t y = ay + row * 2;
        int has_below = (y + 1 < ay + ah);
        uint32_t below = y + 1 < img_h ? y + 1 : img_h - 1;
        const uint32_t *p0 = pixels + (size_t)y * img_w + ax;
        const uint32_t *p1 = pixels + (size_t)below * img_w + ax;
        uint8_t *y0 = planes + (size_t)y * pw + ax;
        uint8_t *y1 = planes + (size_t)(y + 1) * pw + ax;
        uint8_t *u = planes + luma + (size_t)(y / 2) * half + ax / 2;
        uint8_t *v = u + cs;
        uint32_t pairs = aw / 2;
        for (uint32_t col = 0; col < pairs; col++) {
            uint32_t x = col * 2;
            uint32_t a = p0[x], b = p0[x + 1], c = p1[x], d = p1[x + 1];
            int32_t ra = (int32_t)((a >> 16) & 255u), ga = (int32_t)((a >> 8) & 255u), ba = (int32_t)(a & 255u);
            int32_t rb = (int32_t)((b >> 16) & 255u), gb = (int32_t)((b >> 8) & 255u), bb = (int32_t)(b & 255u);
            int32_t rc = (int32_t)((c >> 16) & 255u), gc = (int32_t)((c >> 8) & 255u), bc = (int32_t)(c & 255u);
            int32_t rd = (int32_t)((d >> 16) & 255u), gd = (int32_t)((d >> 8) & 255u), bd = (int32_t)(d & 255u);
            y0[x] = (uint8_t)((54 * ra + 183 * ga + 18 * ba) >> 8);
            y0[x + 1] = (uint8_t)((54 * rb + 183 * gb + 18 * bb) >> 8);
            if (has_below) {
                y1[x] = (uint8_t)((54 * rc + 183 * gc + 18 * bc) >> 8);
                y1[x + 1] = (uint8_t)((54 * rd + 183 * gd + 18 * bd) >> 8);
            }
            int32_t r = (ra + rb + rc + rd) >> 2;
            int32_t g = (ga + gb + gc + gd) >> 2;
            int32_t l = (ba + bb + bc + bd) >> 2;
            u[col] = (uint8_t)(((-29 * r - 99 * g + 128 * l) >> 8) + 128);
            v[col] = (uint8_t)(((128 * r - 116 * g - 12 * l) >> 8) + 128);
        }
        if (aw & 1u) {
            uint32_t x = pairs * 2;
            uint32_t a = p0[x], c = p1[x];
            int32_t ra = (int32_t)((a >> 16) & 255u), ga = (int32_t)((a >> 8) & 255u), ba = (int32_t)(a & 255u);
            int32_t rc = (int32_t)((c >> 16) & 255u), gc = (int32_t)((c >> 8) & 255u), bc = (int32_t)(c & 255u);
            y0[x] = (uint8_t)((54 * ra + 183 * ga + 18 * ba) >> 8);
            if (has_below) y1[x] = (uint8_t)((54 * rc + 183 * gc + 18 * bc) >> 8);
            int32_t r = (ra + ra + rc + rc) >> 2;
            int32_t g = (ga + ga + gc + gc) >> 2;
            int32_t l = (ba + ba + bc + bc) >> 2;
            u[pairs] = (uint8_t)(((-29 * r - 99 * g + 128 * l) >> 8) + 128);
            v[pairs] = (uint8_t)(((128 * r - 116 * g - 12 * l) >> 8) + 128);
        }
    }
}

/* Converts `area` from strided I420 planes directly into ARGB `pixels`, sharing chroma per 2x2 block. */
static void show_strided(const uint8_t *y_plane, size_t y_stride,
                         const uint8_t *u_plane, const uint8_t *v_plane, size_t uv_stride,
                         uint32_t max_w, uint32_t max_h,
                         uint32_t *pixels, size_t pixel_count, uint32_t img_w, uint32_t img_h,
                         uint32_t ax, uint32_t ay, uint32_t aw, uint32_t ah) {
    if (aw == 0 || ah == 0) return;
    if ((uint64_t)ax + aw > img_w || (uint64_t)ay + ah > img_h) return;
    if ((uint64_t)ax + aw > max_w || (uint64_t)ay + ah > max_h) return;
    if (pixel_count < (size_t)img_w * img_h) return;
    uint32_t end_x = ax + aw;
    uint32_t end_y = ay + ah;
    for (uint32_t y = ay; y < end_y;) {
        int has_next = (y + 1 < end_y) && ((y & 1u) == 0);
        const uint8_t *y0 = y_plane + (size_t)y * y_stride;
        const uint8_t *y1 = y0 + y_stride;
        const uint8_t *u = u_plane + (size_t)(y / 2) * uv_stride;
        const uint8_t *v = v_plane + (size_t)(y / 2) * uv_stride;
        uint32_t *d0 = pixels + (size_t)y * img_w;
        uint32_t *d1 = d0 + img_w;
        uint32_t x = ax;
        if (x & 1u) {
            int32_t b = (int32_t)u[x / 2] - 128;
            int32_t r = (int32_t)v[x / 2] - 128;
            int32_t dr = 403 * r, dg = -48 * b - 120 * r, db = 475 * b;
            int32_t l = (int32_t)y0[x] << 8;
            d0[x] = 0xFF000000u | (clamp_u8(l + dr) << 16) | (clamp_u8(l + dg) << 8) | clamp_u8(l + db);
            if (has_next) {
                l = (int32_t)y1[x] << 8;
                d1[x] = 0xFF000000u | (clamp_u8(l + dr) << 16) | (clamp_u8(l + dg) << 8) | clamp_u8(l + db);
            }
            x++;
        }
        for (; x + 1 < end_x; x += 2) {
            int32_t b = (int32_t)u[x / 2] - 128;
            int32_t r = (int32_t)v[x / 2] - 128;
            int32_t dr = 403 * r, dg = -48 * b - 120 * r, db = 475 * b;
            int32_t l0 = (int32_t)y0[x] << 8;
            int32_t l1 = (int32_t)y0[x + 1] << 8;
            d0[x] = 0xFF000000u | (clamp_u8(l0 + dr) << 16) | (clamp_u8(l0 + dg) << 8) | clamp_u8(l0 + db);
            d0[x + 1] = 0xFF000000u | (clamp_u8(l1 + dr) << 16) | (clamp_u8(l1 + dg) << 8) | clamp_u8(l1 + db);
            if (has_next) {
                int32_t l2 = (int32_t)y1[x] << 8;
                int32_t l3 = (int32_t)y1[x + 1] << 8;
                d1[x] = 0xFF000000u | (clamp_u8(l2 + dr) << 16) | (clamp_u8(l2 + dg) << 8) | clamp_u8(l2 + db);
                d1[x + 1] = 0xFF000000u | (clamp_u8(l3 + dr) << 16) | (clamp_u8(l3 + dg) << 8) | clamp_u8(l3 + db);
            }
        }
        if (x < end_x) {
            int32_t b = (int32_t)u[x / 2] - 128;
            int32_t r = (int32_t)v[x / 2] - 128;
            int32_t dr = 403 * r, dg = -48 * b - 120 * r, db = 475 * b;
            int32_t l = (int32_t)y0[x] << 8;
            d0[x] = 0xFF000000u | (clamp_u8(l + dr) << 16) | (clamp_u8(l + dg) << 8) | clamp_u8(l + db);
            if (has_next) {
                l = (int32_t)y1[x] << 8;
                d1[x] = 0xFF000000u | (clamp_u8(l + dr) << 16) | (clamp_u8(l + dg) << 8) | clamp_u8(l + db);
            }
        }
        y += has_next ? 2 : 1;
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
 * intermediate full-frame plane copy. Returns 1 if a picture was drawn, 0 if more data is needed, -1 on error. */
int32_t rh_decode_show(rh_decoders *d, uint32_t id, const uint8_t *data, size_t size,
                       uint32_t *pixels, size_t pixel_count, uint32_t img_w, uint32_t img_h,
                       const uint32_t *rects, size_t rect_words) {
    if (size > INT32_MAX || pixel_count < (size_t)img_w * img_h) return -1;
    ISVCDecoder *decoder = find_stream(d, id);
    if (!decoder) return -1;
    unsigned char *from[3] = {0};
    SBufferInfo info = {0};
    if ((*decoder)->DecodeFrameNoDelay(decoder, data, (int)size, from, &info) != 0) return -1;
    if (info.iBufferStatus != 1) return 0;
    const SSysMEMBuffer *m = &info.UsrData.sSystemBuffer;
    if (m->iFormat != videoFormatI420 || m->iWidth <= 0 || m->iHeight <= 0) return -1;
    for (size_t i = 0; i + 4 <= rect_words; i += 4) {
        show_strided(from[0], (size_t)m->iStride[0], from[1], from[2], (size_t)m->iStride[1],
                     (uint32_t)m->iWidth, (uint32_t)m->iHeight,
                     pixels, pixel_count, img_w, img_h,
                     rects[i], rects[i + 1], rects[i + 2], rects[i + 3]);
    }
    return 1;
}

/* Decodes the next picture of stream `id` into planes of `width` by `height` pixels, laid out as for
 * `rh_encode`. Parts the picture does not cover stay as they are. Returns 1 if there was a picture, 0
 * if the stream needs more data first, -1 if it is broken. */
int32_t rh_decode(rh_decoders *d, uint32_t id, const uint8_t *data, size_t size, uint8_t *planes, size_t count,
                  uint32_t width, uint32_t height) {
    size_t luma = (size_t)width * height;
    if (count < luma + luma / 2 || size > INT32_MAX) return -1;
    ISVCDecoder *decoder = find_stream(d, id);
    if (!decoder) return -1;
    unsigned char *from[3] = {0};
    SBufferInfo info = {0};
    if ((*decoder)->DecodeFrameNoDelay(decoder, data, (int)size, from, &info) != 0) return -1;
    if (info.iBufferStatus != 1) return 0;
    const SSysMEMBuffer *m = &info.UsrData.sSystemBuffer;
    if (m->iFormat != videoFormatI420 || m->iWidth <= 0 || m->iHeight <= 0) return -1;
    uint8_t *to = planes;
    for (int plane = 0; plane < 3; plane++) {
        size_t across = plane ? width / 2 : width, down = plane ? height / 2 : height;
        size_t have_across = (size_t)(plane ? m->iWidth / 2 : m->iWidth), have_down = (size_t)(plane ? m->iHeight / 2 : m->iHeight);
        size_t line = have_across < across ? have_across : across;
        for (size_t y = 0; y < down && y < have_down; y++) memcpy(to + y * across, from[plane] + y * (size_t)m->iStride[plane ? 1 : 0], line);
        to += across * down;
    }
    return 1;
}
