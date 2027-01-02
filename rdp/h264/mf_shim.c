/* H.264 with Media Foundation, which Windows has without OpenH264. It is looked up when first needed, as
 * some editions of Windows lack it. Trusted native code. */
#define COBJMACROS
#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mftransform.h>
#include <strmif.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "mf_shim.h"

/* Spelled out, so that no library with their values is needed. */
#define ID(name, a, b, c, d, e, f, g, h, i, j, k) static const GUID name = {a, b, c, {d, e, f, g, h, i, j, k}}
ID(decoder_class, 0x62ce7e72, 0x4c71, 0x4d20, 0xb1, 0x5d, 0x45, 0x28, 0x31, 0xa8, 0x7d, 0x9d);
ID(encoder_class, 0x6ca50344, 0x051a, 0x4ded, 0x97, 0x79, 0xa4, 0x33, 0x05, 0x16, 0x5e, 0x35);
ID(transform_id, 0xbf94c121, 0x5b05, 0x4e6f, 0x80, 0x00, 0xba, 0x59, 0x89, 0x61, 0x41, 0x4d);
ID(codec_api_id, 0x901db4c7, 0x31ce, 0x41a2, 0x85, 0xdc, 0x8f, 0xa0, 0xbf, 0x41, 0xb8, 0xda);
ID(major_type, 0x48eba18e, 0xf8c9, 0x4687, 0xbf, 0x11, 0x0a, 0x74, 0xc9, 0xf9, 0x6a, 0x8f);
ID(subtype, 0xf7e34c9a, 0x42e8, 0x4714, 0xb7, 0x4b, 0xcb, 0x29, 0xd7, 0x2c, 0x35, 0xe5);
ID(frame_size, 0x1652c33d, 0xd6b2, 0x4012, 0xb8, 0x34, 0x72, 0x03, 0x08, 0x49, 0xa3, 0x7d);
ID(frame_rate, 0xc459a2e8, 0x3d2c, 0x4e44, 0xb1, 0x32, 0xfe, 0xe5, 0x15, 0x6c, 0x7b, 0xb0);
ID(interlace_mode, 0xe2724bb8, 0xe676, 0x4806, 0xb4, 0xb2, 0xa8, 0xd6, 0xef, 0xb4, 0x4c, 0xcd);
ID(bitrate, 0x20332624, 0xfb0d, 0x4d9e, 0xbd, 0x0d, 0xcb, 0xf6, 0x78, 0x6c, 0x10, 0x2e);
ID(default_stride, 0x644b4e48, 0x1e02, 0x4516, 0xb0, 0xeb, 0xc0, 0x1c, 0xa9, 0xd4, 0x9a, 0xc6);
ID(profile, 0xad76a80b, 0x2d5c, 0x4e0b, 0xb3, 0x75, 0x64, 0xe5, 0x20, 0x13, 0x70, 0x36);
ID(video, 0x73646976, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
ID(h264, 0x34363248, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
ID(iyuv, 0x56555949, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
ID(low_latency, 0x9c27891a, 0xed7a, 0x40e1, 0x88, 0xe8, 0xb2, 0x27, 0x27, 0xa0, 0x24, 0xee);
ID(rate_control, 0x1c0608e9, 0x370c, 0x4710, 0x8a, 0x58, 0xcb, 0x61, 0x81, 0xc4, 0x24, 0x23);
ID(quality_vs_speed, 0x98332df8, 0x03cd, 0x476b, 0x89, 0xfa, 0x3f, 0x9e, 0x44, 0x2d, 0xec, 0x9f);
ID(worker_threads, 0xb0c8bf60, 0x16f7, 0x4951, 0xa3, 0x0b, 0x1d, 0xb1, 0x60, 0x92, 0x93, 0xd6);
ID(frame_quantizer, 0x2cb5696b, 0x23fb, 0x4ce1, 0xa0, 0xf9, 0xef, 0x5b, 0x90, 0xfd, 0x55, 0xca);
ID(key_frame_distance, 0x95f31b26, 0x95a4, 0x41aa, 0x93, 0x03, 0x24, 0x6a, 0x7f, 0xc6, 0xee, 0xf1);
ID(b_frames, 0x8d390aac, 0xdc5c, 0x4200, 0xb5, 0x7f, 0x81, 0x4d, 0x04, 0xba, 0xba, 0xb2);

enum { QUALITY_MODE = 3, BASE_PROFILE = 66, PROGRESSIVE = 2, FRAMES_PER_SECOND = 60, TICKS = 10000000 };
enum { LONGEST_WAIT = 500 }; /* for a frame, in milliseconds */

static HRESULT (WINAPI *make_sample)(IMFSample **);
static HRESULT (WINAPI *make_buffer)(DWORD, IMFMediaBuffer **);
static HRESULT (WINAPI *make_type)(IMFMediaType **);
static INIT_ONCE once = INIT_ONCE_STATIC_INIT;

static FARPROC find(HMODULE library, const char *name) { return library ? GetProcAddress(library, name) : NULL; }

static BOOL CALLBACK prepare(PINIT_ONCE o, PVOID p, PVOID *q) {
    (void)o; (void)p; (void)q;
    HMODULE library = LoadLibraryExW(L"mfplat.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    HRESULT (WINAPI *begin)(ULONG, DWORD) = (HRESULT (WINAPI *)(ULONG, DWORD))(void *)find(library, "MFStartup");
    make_sample = (HRESULT (WINAPI *)(IMFSample **))(void *)find(library, "MFCreateSample");
    make_buffer = (HRESULT (WINAPI *)(DWORD, IMFMediaBuffer **))(void *)find(library, "MFCreateMemoryBuffer");
    make_type = (HRESULT (WINAPI *)(IMFMediaType **))(void *)find(library, "MFCreateMediaType");
    CO_MTA_USAGE_COOKIE cookie;
    /* Calls come from any thread of a pool, none of which has to know about COM then. */
    return begin && make_sample && make_buffer && make_type && SUCCEEDED(CoIncrementMTAUsage(&cookie)) &&
           SUCCEEDED(begin(MF_VERSION, MFSTARTUP_LITE));
}

static IMFTransform *make_transform(const GUID *class_id) {
    IMFTransform *t = NULL;
    if (!InitOnceExecuteOnce(&once, prepare, NULL, NULL)) return NULL;
    return SUCCEEDED(CoCreateInstance(class_id, NULL, CLSCTX_INPROC_SERVER, &transform_id, (void **)&t)) ? t : NULL;
}

static IMFMediaType *video_type(const GUID *format) {
    IMFMediaType *type = NULL;
    if (FAILED(make_type(&type))) return NULL;
    if (SUCCEEDED(IMFMediaType_SetGUID(type, &major_type, &video)) && SUCCEEDED(IMFMediaType_SetGUID(type, &subtype, format))) return type;
    IMFMediaType_Release(type);
    return NULL;
}

/* A sample with room for `size` bytes, filled with `data` if there is any. */
static IMFSample *sample_of(const uint8_t *data, DWORD size, LONGLONG time) {
    IMFMediaBuffer *buffer = NULL;
    IMFSample *sample = NULL;
    BYTE *to;
    if (FAILED(make_buffer(size, &buffer))) return NULL;
    bool ok = SUCCEEDED(make_sample(&sample)) && SUCCEEDED(IMFSample_AddBuffer(sample, buffer));
    if (ok && data) {
        ok = SUCCEEDED(IMFMediaBuffer_Lock(buffer, &to, NULL, NULL));
        if (ok) {
            memcpy(to, data, size);
            IMFMediaBuffer_Unlock(buffer);
            ok = SUCCEEDED(IMFMediaBuffer_SetCurrentLength(buffer, size));
        }
    }
    IMFMediaBuffer_Release(buffer);
    if (ok) ok = SUCCEEDED(IMFSample_SetSampleTime(sample, time)) && SUCCEEDED(IMFSample_SetSampleDuration(sample, TICKS / FRAMES_PER_SECOND));
    if (ok) return sample;
    if (sample) IMFSample_Release(sample);
    return NULL;
}

/* Takes the next result out of `t`; the caller releases it. */
static HRESULT next_output(IMFTransform *t, IMFSample **result) {
    MFT_OUTPUT_STREAM_INFO info = {0};
    MFT_OUTPUT_DATA_BUFFER out = {0};
    DWORD status = 0;
    *result = NULL;
    HRESULT hr = IMFTransform_GetOutputStreamInfo(t, 0, &info);
    if (FAILED(hr)) return hr;
    if (!(info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES))) {
        out.pSample = sample_of(NULL, info.cbSize ? info.cbSize : 1, 0);
        if (!out.pSample) return E_OUTOFMEMORY;
    }
    hr = IMFTransform_ProcessOutput(t, 0, 1, &out, &status);
    if (out.pEvents) IMFCollection_Release(out.pEvents);
    if (SUCCEEDED(hr)) *result = out.pSample;
    else if (out.pSample) IMFSample_Release(out.pSample);
    return hr;
}

static void begin_stream(IMFTransform *t) {
    IMFTransform_ProcessMessage(t, MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    IMFTransform_ProcessMessage(t, MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
}

struct rh_mf_decoder {
    IMFTransform *transform;
    LONGLONG time;
    UINT32 stride, rows;       /* of the luma plane */
    IMFSample *shown;          /* the last frame, whose buffer is locked */
    IMFMediaBuffer *buffer;
};

static void let_go(rh_mf_decoder *d) {
    if (d->buffer) { IMFMediaBuffer_Unlock(d->buffer); IMFMediaBuffer_Release(d->buffer); }
    if (d->shown) IMFSample_Release(d->shown);
    d->buffer = NULL;
    d->shown = NULL;
}

/* Asks for frames in three planes and learns how large they are. */
static bool choose_output(rh_mf_decoder *d) {
    IMFMediaType *type = NULL;
    for (DWORD i = 0; SUCCEEDED(IMFTransform_GetOutputAvailableType(d->transform, 0, i, &type)); i++) {
        GUID format;
        UINT64 size = 0;
        UINT32 stride = 0;
        bool ok = SUCCEEDED(IMFMediaType_GetGUID(type, &subtype, &format)) && IsEqualGUID(&format, &iyuv) &&
                  SUCCEEDED(IMFMediaType_GetUINT64(type, &frame_size, &size)) && SUCCEEDED(IMFTransform_SetOutputType(d->transform, 0, type, 0));
        if (ok && (FAILED(IMFMediaType_GetUINT32(type, &default_stride, &stride)) || (INT32)stride <= 0)) stride = (UINT32)(size >> 32);
        IMFMediaType_Release(type);
        if (!ok) continue;
        d->stride = stride;
        d->rows = (UINT32)size;
        return stride > 0 && d->rows > 0 && stride <= 16384 && d->rows <= 16384;
    }
    return false;
}

rh_mf_decoder *rh_mf_decoder_open(void) {
    rh_mf_decoder *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    d->transform = make_transform(&decoder_class);
    IMFAttributes *attributes = NULL;
    if (d->transform && SUCCEEDED(IMFTransform_GetAttributes(d->transform, &attributes))) {
        IMFAttributes_SetUINT32(attributes, &low_latency, 1);
        IMFAttributes_Release(attributes);
    }
    IMFMediaType *type = d->transform ? video_type(&h264) : NULL;
    bool ok = type && SUCCEEDED(IMFMediaType_SetUINT32(type, &interlace_mode, PROGRESSIVE)) &&
              SUCCEEDED(IMFTransform_SetInputType(d->transform, 0, type, 0)) && choose_output(d);
    if (type) IMFMediaType_Release(type);
    if (!ok) { rh_mf_decoder_close(d); return NULL; }
    begin_stream(d->transform);
    return d;
}

void rh_mf_decoder_close(rh_mf_decoder *d) {
    let_go(d);
    if (d->transform) IMFTransform_Release(d->transform);
    free(d);
}

/* Keeps the newest frame that is ready. Returns 1 if there was one, 0 if not, -1 if the stream is broken. */
static int32_t take_frames(rh_mf_decoder *d) {
    int32_t found = 0;
    for (;;) {
        IMFSample *sample;
        HRESULT hr = next_output(d->transform, &sample);
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return found;
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            if (!choose_output(d)) return -1;
            continue;
        }
        if (FAILED(hr) || !sample) return -1;
        let_go(d);
        d->shown = sample;
        found = 1;
    }
}

/* Whether `data` has a slice of a frame, and not only parameters. */
static bool has_slice(const uint8_t *data, size_t size) {
    for (size_t i = 0; i + 3 < size; i++) {
        if (data[i] || data[i + 1] || data[i + 2] != 1) continue;
        int kind = data[i + 3] & 31;
        if (kind == 1 || kind == 5) return true;
    }
    return false;
}

/* The decoder works on threads of its own and can ask for more input just before a frame is ready. */
static int32_t wait_for_frame(rh_mf_decoder *d) {
    const ULONGLONG end = GetTickCount64() + LONGEST_WAIT;
    int32_t found = take_frames(d);
    for (int tries = 0; found == 0 && GetTickCount64() < end; tries++) {
        Sleep(tries < 16 ? 0 : 1);
        found = take_frames(d);
    }
    return found;
}

int32_t rh_mf_decode(rh_mf_decoder *d, const uint8_t *data, size_t size, rh_frame *frame) {
    if (size == 0 || size > INT32_MAX) return -1;
    let_go(d);
    IMFSample *sample = sample_of(data, (DWORD)size, d->time);
    if (!sample) return -1;
    d->time += TICKS / FRAMES_PER_SECOND;
    HRESULT hr = IMFTransform_ProcessInput(d->transform, 0, sample, 0);
    if (hr == MF_E_NOTACCEPTING && take_frames(d) >= 0) hr = IMFTransform_ProcessInput(d->transform, 0, sample, 0);
    IMFSample_Release(sample);
    if (FAILED(hr) || (has_slice(data, size) ? wait_for_frame(d) : take_frames(d)) < 0) return -1;
    if (!d->shown) return 0;
    BYTE *bytes = NULL;
    DWORD length = 0;
    if (FAILED(IMFSample_ConvertToContiguousBuffer(d->shown, &d->buffer))) return -1;
    if (FAILED(IMFMediaBuffer_Lock(d->buffer, &bytes, NULL, &length))) {
        IMFMediaBuffer_Release(d->buffer);
        d->buffer = NULL;
        return -1;
    }
    size_t luma = (size_t)d->stride * d->rows, half = d->stride / 2, chroma = half * (d->rows / 2);
    if (length < luma + 2 * chroma) return -1;
    *frame = (rh_frame){{bytes, bytes + luma, bytes + luma + chroma}, d->stride, (uint32_t)half, d->stride, d->rows};
    return 1;
}

struct rh_mf_encoder {
    IMFTransform *transform;
    ICodecAPI *settings;
    LONGLONG time;
    size_t frame_bytes;
    uint8_t *coded;
    size_t used, room;
};

static bool set_number(rh_mf_encoder *e, const GUID *what, ULONG value) {
    VARIANT v = {0};
    V_VT(&v) = VT_UI4;
    V_UI4(&v) = value;
    return SUCCEEDED(ICodecAPI_SetValue(e->settings, what, &v));
}

int32_t rh_mf_set_quantizer(rh_mf_encoder *e, uint32_t quantizer) {
    VARIANT v = {0};
    V_VT(&v) = VT_UI8;
    V_UI8(&v) = quantizer | (ULONGLONG)quantizer << 16 | (ULONGLONG)quantizer << 32; /* for I, P and B frames */
    return SUCCEEDED(ICodecAPI_SetValue(e->settings, &frame_quantizer, &v)) ? 0 : -1;
}

static bool set_types(rh_mf_encoder *e, uint32_t width, uint32_t height) {
    const UINT64 size = (UINT64)width << 32 | height, rate = (UINT64)FRAMES_PER_SECOND << 32 | 1;
    IMFMediaType *coded = video_type(&h264), *plain = video_type(&iyuv);
    bool ok = coded && plain;
    IMFMediaType *both[2] = {coded, plain};
    for (int i = 0; ok && i < 2; i++)
        ok = SUCCEEDED(IMFMediaType_SetUINT64(both[i], &frame_size, size)) && SUCCEEDED(IMFMediaType_SetUINT64(both[i], &frame_rate, rate)) &&
             SUCCEEDED(IMFMediaType_SetUINT32(both[i], &interlace_mode, PROGRESSIVE));
    /* It wants a rate, but the quantizer decides. In other profiles some decoders hold frames back, to
     * put them in order. */
    ok = ok && SUCCEEDED(IMFMediaType_SetUINT32(coded, &bitrate, 20000000)) && SUCCEEDED(IMFMediaType_SetUINT32(coded, &profile, BASE_PROFILE)) &&
         SUCCEEDED(IMFTransform_SetOutputType(e->transform, 0, coded, 0)) && SUCCEEDED(IMFTransform_SetInputType(e->transform, 0, plain, 0));
    if (coded) IMFMediaType_Release(coded);
    if (plain) IMFMediaType_Release(plain);
    return ok;
}

rh_mf_encoder *rh_mf_encoder_open(uint32_t width, uint32_t height, uint32_t quantizer, uint32_t threads) {
    rh_mf_encoder *e = calloc(1, sizeof *e);
    if (!e) return NULL;
    e->frame_bytes = (size_t)width * height * 3 / 2;
    e->transform = make_transform(&encoder_class);
    bool ok = e->transform && SUCCEEDED(IMFTransform_QueryInterface(e->transform, &codec_api_id, (void **)&e->settings));
    if (ok) {
        VARIANT yes = {0};
        V_VT(&yes) = VT_BOOL;
        V_BOOL(&yes) = VARIANT_TRUE;
        ok = set_number(e, &rate_control, QUALITY_MODE) && SUCCEEDED(ICodecAPI_SetValue(e->settings, &low_latency, &yes));
        /* It works without these, only not as well. */
        set_number(e, &quality_vs_speed, 0);
        set_number(e, &worker_threads, threads);
        set_number(e, &b_frames, 0);
    }
    ok = ok && rh_mf_set_quantizer(e, quantizer) == 0 && set_types(e, width, height);
    if (!ok) { rh_mf_encoder_close(e); return NULL; }
    set_number(e, &key_frame_distance, 0x7FFFFFFF); /* the link loses nothing, so one key frame is enough */
    begin_stream(e->transform);
    return e;
}

void rh_mf_encoder_close(rh_mf_encoder *e) {
    if (e->settings) ICodecAPI_Release(e->settings);
    if (e->transform) IMFTransform_Release(e->transform);
    free(e->coded);
    free(e);
}

static bool append(rh_mf_encoder *e, IMFSample *sample) {
    IMFMediaBuffer *buffer = NULL;
    BYTE *bytes = NULL;
    DWORD length = 0;
    if (FAILED(IMFSample_ConvertToContiguousBuffer(sample, &buffer))) return false;
    bool ok = SUCCEEDED(IMFMediaBuffer_Lock(buffer, &bytes, NULL, &length));
    if (ok) {
        if (e->used + length > e->room) {
            size_t room = (e->used + length) * 2;
            uint8_t *more = realloc(e->coded, room);
            if (more) { e->coded = more; e->room = room; }
        }
        ok = e->used + length <= e->room;
        if (ok) { memcpy(e->coded + e->used, bytes, length); e->used += length; }
        IMFMediaBuffer_Unlock(buffer);
    }
    IMFMediaBuffer_Release(buffer);
    return ok;
}

static bool take_coded(rh_mf_encoder *e) {
    for (;;) {
        IMFSample *sample;
        HRESULT hr = next_output(e->transform, &sample);
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return true;
        if (FAILED(hr) || !sample) return false;
        bool ok = append(e, sample);
        IMFSample_Release(sample);
        if (!ok) return false;
    }
}

int64_t rh_mf_encode(rh_mf_encoder *e, const uint8_t *planes, size_t count) {
    if (count < e->frame_bytes) return -1;
    e->used = 0;
    IMFSample *sample = sample_of(planes, (DWORD)e->frame_bytes, e->time);
    if (!sample) return -1;
    e->time += TICKS / FRAMES_PER_SECOND;
    HRESULT hr = IMFTransform_ProcessInput(e->transform, 0, sample, 0);
    IMFSample_Release(sample);
    return SUCCEEDED(hr) && take_coded(e) ? (int64_t)e->used : -1;
}

int32_t rh_mf_take(rh_mf_encoder *e, uint8_t *out, size_t count) {
    if (count != e->used) return -1;
    memcpy(out, e->coded, count);
    return 0;
}
