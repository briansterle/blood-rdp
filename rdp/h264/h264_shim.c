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
