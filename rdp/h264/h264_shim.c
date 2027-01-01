/* H.264 encoding with OpenH264, which is looked up when first needed, so that programs work without it.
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

/* NULL if the library is missing or refuses. */
rh_encoder *rh_open(uint32_t width, uint32_t height, uint32_t quantizer, uint32_t threads) {
    static const char *const names[] = {"libopenh264.so.8", "libopenh264.so.7", "libopenh264.so", "libopenh264.dylib"};
    rh_encoder *e = calloc(1, sizeof *e);
    if (!e) return NULL;
    e->width = (int)width;
    e->height = (int)height;
    for (size_t i = 0; i < sizeof names / sizeof *names && !e->library; i++) e->library = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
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
