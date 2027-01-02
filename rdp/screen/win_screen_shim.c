/* Captures the primary Windows monitor with DXGI Desktop Duplication on Direct3D 11 and plays input
 * with SendInput.
 *
 * Windows lets a program duplicate a monitor only once, so all screens that are open share one
 * capture, which lives as long as the last of them. Its thread blocks in AcquireNextFrame, as DXGI
 * has nothing else to wait on, copies what changed to a texture that the processor can read, and
 * signals the event of each screen.
 *
 * AcquireNextFrame keeps the device locked while it waits. Whoever else used the device would have to
 * wait for the next change of the screen, so only the thread does, and leaves the texture mapped for
 * rs_grab. */
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const GUID RS_IID_IDXGIDevice = {
    0x54ec77fa, 0x1377, 0x44e6, {0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c}};
static const GUID RS_IID_IDXGIOutput1 = {
    0x00cddea8, 0x939b, 0x4b83, {0xa3, 0x40, 0xa6, 0x85, 0x22, 0x66, 0x66, 0xcc}};
static const GUID RS_IID_IDXGIOutput6 = {
    0x068346e8, 0xaaec, 0x4b84, {0xad, 0xd7, 0x13, 0x7f, 0x51, 0x3f, 0x77, 0xa1}};
static const GUID RS_IID_ID3D11Texture2D = {
    0x6f15aaf2, 0xd208, 0x4e89, {0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c}};

enum {
    RS_MAX_PENDING = 256,
    RS_MAX_META = 16u * 1024u * 1024u,
    RS_MAX_POINTER_BYTES = 384u * 384u * 4u,
    /* Nothing ends AcquireNextFrame early, so this is how long closing may take. */
    RS_ACQUIRE_TIMEOUT_MS = 250,
    RS_REOPEN_MIN_MS = 50,
    RS_REOPEN_MAX_MS = 500,
    RS_EXTENDED_BIT = 0x100
};

typedef struct rs_rect {
    uint32_t x, y, w, h;
} rs_rect;

/* One client's view of the capture. */
typedef struct rs_screen {
    struct rs_capture *capture;
    struct rs_screen *next;
    HANDLE event; /* set when something changed, or by rs_wake */
    uint32_t width, height; /* as the client knows it */
    rs_rect pending[RS_MAX_PENDING];
    size_t pending_count;
    uint32_t cursor_seen;
} rs_screen;

typedef struct rs_capture {
    CRITICAL_SECTION lock; /* for all below that the thread does not keep to itself */
    HANDLE stop;
    HANDLE thread;
    rs_screen *screens;
    int lost; /* the graphics device is gone for good */

    ID3D11Device *device;
    ID3D11DeviceContext *ctx;
    ID3D11Texture2D *staging;
    const uint8_t *pixels; /* of `staging` while it is mapped, or NULL */
    size_t pitch;
    uint32_t width, height;
    int32_t origin_x, origin_y; /* of the monitor on the desktop of all monitors */
    int has_frame;

    int cursor_hidden;
    int has_cursor_shape;
    uint32_t cursor_serial;
    uint32_t cursor_w, cursor_h, cursor_hot_x, cursor_hot_y;
    uint32_t *cursor_pixels;
    size_t cursor_cap;

    /* For a monitor in HDR, whose frames are drawn to `plain` as they would look without. */
    int is_hdr;
    ID3D11VertexShader *cover;
    ID3D11PixelShader *flatten;
    ID3D11Buffer *white;
    ID3D11Texture2D *plain;
    ID3D11RenderTargetView *plain_view;

    /* The thread's own. */
    IDXGIOutputDuplication *dupl;
    int whole; /* the next frame is copied as a whole */
    uint8_t *meta_buf;
    size_t meta_cap;
    uint8_t *shape_buf;
    size_t shape_cap;
} rs_capture;

static SRWLOCK rs_shared_lock = SRWLOCK_INIT;
static rs_capture *rs_shared;

typedef BOOL(WINAPI *set_dpi_ctx_fn)(void *);

static INIT_ONCE rs_dpi_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK init_dpi_cb(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once; (void)param; (void)ctx;
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32) {
        FARPROC raw = GetProcAddress(user32, "SetProcessDpiAwarenessContext");
        if (raw) {
            set_dpi_ctx_fn fn = NULL;
            memcpy(&fn, &raw, sizeof(fn));
            /* DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 is (DPI_AWARENESS_CONTEXT)-4. */
            if (fn((void *)(intptr_t)-4)) return TRUE;
            /* Fall back to DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE (-3). */
            if (fn((void *)(intptr_t)-3)) return TRUE;
        }
    }
    SetProcessDPIAware();
    return TRUE;
}

static void ensure_dpi_aware(void) {
    InitOnceExecuteOnce(&rs_dpi_once, init_dpi_cb, NULL, NULL);
}

static void join_rect(rs_rect *dst, rs_rect add) {
    uint32_t x0 = dst->x < add.x ? dst->x : add.x;
    uint32_t y0 = dst->y < add.y ? dst->y : add.y;
    uint32_t r0 = dst->x + dst->w;
    uint32_t r1 = add.x + add.w;
    uint32_t b0 = dst->y + dst->h;
    uint32_t b1 = add.y + add.h;
    uint32_t right = r0 > r1 ? r0 : r1;
    uint32_t bottom = b0 > b1 ? b0 : b1;
    dst->x = x0;
    dst->y = y0;
    dst->w = right - x0;
    dst->h = bottom - y0;
}

static int clip_rect(RECT r, uint32_t width, uint32_t height, rs_rect *out) {
    if (width == 0 || height == 0 || r.right <= r.left || r.bottom <= r.top) return 0;
    int64_t x0 = r.left < 0 ? 0 : (r.left > (int64_t)width ? (int64_t)width : r.left);
    int64_t y0 = r.top < 0 ? 0 : (r.top > (int64_t)height ? (int64_t)height : r.top);
    int64_t x1 = r.right < 0 ? 0 : (r.right > (int64_t)width ? (int64_t)width : r.right);
    int64_t y1 = r.bottom < 0 ? 0 : (r.bottom > (int64_t)height ? (int64_t)height : r.bottom);
    if (x1 <= x0 || y1 <= y0) return 0;
    out->x = (uint32_t)x0;
    out->y = (uint32_t)y0;
    out->w = (uint32_t)(x1 - x0);
    out->h = (uint32_t)(y1 - y0);
    return 1;
}

static int ensure_buf(uint8_t **buf, size_t *cap, size_t need, size_t limit) {
    if (need > limit) return 0;
    if (need <= *cap) return 1;
    uint8_t *next = realloc(*buf, need);
    if (!next) return 0;
    *buf = next;
    *cap = need;
    return 1;
}

static void add_pending(rs_screen *v, rs_rect r) {
    if (v->pending_count < RS_MAX_PENDING) v->pending[v->pending_count++] = r;
    else join_rect(&v->pending[RS_MAX_PENDING - 1], r);
}

static void add_whole(rs_screen *v) {
    v->pending[0] = (rs_rect){0, 0, v->capture->width, v->capture->height};
    v->pending_count = 1;
}

static void tell_all(rs_capture *s) {
    for (rs_screen *v = s->screens; v; v = v->next) SetEvent(v->event);
}

static HRESULT create_device(rs_capture *s) {
    static const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
    };
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, levels,
                                   (UINT)(sizeof(levels) / sizeof(levels[0])), D3D11_SDK_VERSION,
                                   &s->device, NULL, &s->ctx);
    if (FAILED(hr)) {
        fprintf(stderr, "blood-rdp-server: D3D11CreateDevice failed (0x%08lx)\n", (unsigned long)hr);
        return hr;
    }
    return hr;
}

static void unmap_staging(rs_capture *s) {
    if (s->pixels) ID3D11DeviceContext_Unmap(s->ctx, (ID3D11Resource *)s->staging, 0);
    s->pixels = NULL;
}

/* Waits until the graphics card has copied everything. */
static void map_staging(rs_capture *s) {
    D3D11_MAPPED_SUBRESOURCE map;
    memset(&map, 0, sizeof(map));
    if (FAILED(ID3D11DeviceContext_Map(s->ctx, (ID3D11Resource *)s->staging, 0, D3D11_MAP_READ, 0, &map))) return;
    s->pixels = map.pData;
    s->pitch = map.RowPitch;
}

static HRESULT create_staging(rs_capture *s, uint32_t width, uint32_t height) {
    unmap_staging(s);
    if (s->staging) ID3D11Texture2D_Release(s->staging);
    s->staging = NULL;
    D3D11_TEXTURE2D_DESC desc;
    memset(&desc, 0, sizeof(desc));
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    return ID3D11Device_CreateTexture2D(s->device, &desc, NULL, &s->staging);
}

static void release_duplication(rs_capture *s) {
    if (s->dupl) IDXGIOutputDuplication_Release(s->dupl);
    s->dupl = NULL;
}

/* HDR frames are linear, with 1.0 at 80 nits, while the white of most programs is where the user wants it. */
static const char rs_shaders[] =
    "Texture2D<float4> frame; cbuffer b { float white; };"
    "float4 cover(uint i : SV_VertexID) : SV_Position { return float4(i == 1 ? 3 : -1, i == 2 ? -3 : 1, 0, 1); }"
    "float4 flatten(float4 at : SV_Position) : SV_Target {"
    "  float3 c = saturate(frame.Load(int3(at.xy, 0)).rgb / white);"
    "  return float4(c <= 0.0031308 ? 12.92 * c : 1.055 * pow(c, 1 / 2.4) - 0.055, 1);"
    "}";

static ID3DBlob *compile(const char *entry, const char *target) {
    HMODULE library = LoadLibraryExW(L"d3dcompiler_47.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    FARPROC raw = library ? GetProcAddress(library, "D3DCompile") : NULL;
    pD3DCompile fn = NULL;
    ID3DBlob *code = NULL;
    memcpy(&fn, &raw, sizeof(fn));
    if (fn) fn(rs_shaders, sizeof(rs_shaders) - 1, NULL, NULL, NULL, entry, target, 0, 0, &code, NULL);
    return code;
}

/* How bright white is on the monitor of this name, where 1.0 is 80 nits. */
static float white_level(const WCHAR *name) {
    DISPLAYCONFIG_PATH_INFO paths[32];
    DISPLAYCONFIG_MODE_INFO modes[64];
    UINT32 path_count = 32, mode_count = 64;
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths, &mode_count, modes, NULL) != ERROR_SUCCESS) return 1.0f;
    for (UINT32 i = 0; i < path_count; i++) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source;
        memset(&source, 0, sizeof(source));
        source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source.header.size = sizeof(source);
        source.header.adapterId = paths[i].sourceInfo.adapterId;
        source.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS || wcscmp(source.viewGdiDeviceName, name) != 0) continue;
        DISPLAYCONFIG_SDR_WHITE_LEVEL level;
        memset(&level, 0, sizeof(level));
        level.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
        level.header.size = sizeof(level);
        level.header.adapterId = paths[i].targetInfo.adapterId;
        level.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&level.header) == ERROR_SUCCESS && level.SDRWhiteLevel > 0) return (float)level.SDRWhiteLevel / 1000.0f;
    }
    return 1.0f;
}

static void release_plain(rs_capture *s) {
    if (s->plain_view) ID3D11RenderTargetView_Release(s->plain_view);
    if (s->plain) ID3D11Texture2D_Release(s->plain);
    if (s->white) ID3D11Buffer_Release(s->white);
    s->plain_view = NULL;
    s->plain = NULL;
    s->white = NULL;
}

/* Makes what `draw_plain` needs for frames of this size. */
static HRESULT prepare_plain(rs_capture *s, uint32_t width, uint32_t height, float white) {
    HRESULT hr = S_OK;
    release_plain(s);
    if (!s->cover || !s->flatten) {
        ID3DBlob *cover = compile("cover", "vs_4_0"), *flatten = compile("flatten", "ps_4_0");
        hr = cover && flatten ? S_OK : E_FAIL;
        if (SUCCEEDED(hr) && !s->cover) hr = ID3D11Device_CreateVertexShader(s->device, ID3D10Blob_GetBufferPointer(cover), ID3D10Blob_GetBufferSize(cover), NULL, &s->cover);
        if (SUCCEEDED(hr) && !s->flatten) hr = ID3D11Device_CreatePixelShader(s->device, ID3D10Blob_GetBufferPointer(flatten), ID3D10Blob_GetBufferSize(flatten), NULL, &s->flatten);
        if (cover) ID3D10Blob_Release(cover);
        if (flatten) ID3D10Blob_Release(flatten);
    }
    const float values[4] = {white, 0, 0, 0};
    D3D11_BUFFER_DESC constants = {sizeof(values), D3D11_USAGE_IMMUTABLE, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    D3D11_SUBRESOURCE_DATA data = {values, 0, 0};
    D3D11_TEXTURE2D_DESC desc;
    memset(&desc, 0, sizeof(desc));
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (SUCCEEDED(hr)) hr = ID3D11Device_CreateBuffer(s->device, &constants, &data, &s->white);
    if (SUCCEEDED(hr)) hr = ID3D11Device_CreateTexture2D(s->device, &desc, NULL, &s->plain);
    if (SUCCEEDED(hr)) hr = ID3D11Device_CreateRenderTargetView(s->device, (ID3D11Resource *)s->plain, NULL, &s->plain_view);
    if (FAILED(hr)) release_plain(s);
    return hr;
}

/* Draws an HDR frame to `plain`. */
static int draw_plain(rs_capture *s, ID3D11Texture2D *frame) {
    ID3D11ShaderResourceView *view = NULL;
    if (FAILED(ID3D11Device_CreateShaderResourceView(s->device, (ID3D11Resource *)frame, NULL, &view))) return 0;
    D3D11_VIEWPORT port = {0, 0, (float)s->width, (float)s->height, 0, 1};
    ID3D11DeviceContext_RSSetViewports(s->ctx, 1, &port);
    ID3D11DeviceContext_IASetPrimitiveTopology(s->ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(s->ctx, s->cover, NULL, 0);
    ID3D11DeviceContext_PSSetShader(s->ctx, s->flatten, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(s->ctx, 0, 1, &s->white);
    ID3D11DeviceContext_PSSetShaderResources(s->ctx, 0, 1, &view);
    ID3D11DeviceContext_OMSetRenderTargets(s->ctx, 1, &s->plain_view, NULL);
    ID3D11DeviceContext_Draw(s->ctx, 3, 0);
    ID3D11DeviceContext_ClearState(s->ctx);
    ID3D11ShaderResourceView_Release(view);
    return 1;
}

/* The primary monitor is the one at (0, 0). */
static IDXGIOutput *find_primary(IDXGIAdapter *adapter, DXGI_OUTPUT_DESC *desc) {
    IDXGIOutput *out = NULL;
    for (UINT i = 0; SUCCEEDED(IDXGIAdapter_EnumOutputs(adapter, i, &out)); i++) {
        if (SUCCEEDED(IDXGIOutput_GetDesc(out, desc)) && desc->AttachedToDesktop &&
            desc->DesktopCoordinates.left == 0 && desc->DesktopCoordinates.top == 0) return out;
        IDXGIOutput_Release(out);
    }
    return NULL;
}

static const char *refusal(HRESULT hr) {
    switch (hr) {
    case E_ACCESSDENIED: return "the screen is locked or asks for an administrator";
    case DXGI_ERROR_UNSUPPORTED: return "this monitor or graphics card cannot be captured";
    case DXGI_ERROR_NOT_CURRENTLY_AVAILABLE: return "too many programs capture the screen";
    case DXGI_ERROR_SESSION_DISCONNECTED: return "nobody is signed in at the screen";
    default: return "Windows refuses";
    }
}

/* Begins to duplicate the primary monitor and takes over its size. */
static HRESULT open_duplication(rs_capture *s, int log_error) {
    release_duplication(s);
    IDXGIDevice *device = NULL;
    IDXGIAdapter *adapter = NULL;
    IDXGIOutput *output = NULL;
    IDXGIOutput1 *output1 = NULL;
    DXGI_OUTPUT_DESC desc;
    memset(&desc, 0, sizeof(desc));
    HRESULT hr = ID3D11Device_QueryInterface(s->device, &RS_IID_IDXGIDevice, (void **)&device);
    if (SUCCEEDED(hr)) hr = IDXGIDevice_GetAdapter(device, &adapter);
    if (SUCCEEDED(hr)) {
        output = find_primary(adapter, &desc);
        /* A turned monitor's frames come unturned. */
        if (!output || desc.Rotation > DXGI_MODE_ROTATION_IDENTITY) hr = DXGI_ERROR_UNSUPPORTED;
    }
    if (SUCCEEDED(hr)) hr = IDXGIOutput_QueryInterface(output, &RS_IID_IDXGIOutput1, (void **)&output1);
    /* Windows makes frames of 8 bits from HDR too, but with the wrong colors. */
    IDXGIOutput6 *output6 = NULL;
    DXGI_OUTPUT_DESC1 more;
    s->is_hdr = 0;
    if (SUCCEEDED(hr) && SUCCEEDED(IDXGIOutput_QueryInterface(output, &RS_IID_IDXGIOutput6, (void **)&output6))) {
        const DXGI_FORMAT format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        s->is_hdr = SUCCEEDED(IDXGIOutput6_GetDesc1(output6, &more)) && more.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 &&
            SUCCEEDED(prepare_plain(s, (uint32_t)(desc.DesktopCoordinates.right - desc.DesktopCoordinates.left),
                                    (uint32_t)(desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top), white_level(desc.DeviceName))) &&
            SUCCEEDED(IDXGIOutput6_DuplicateOutput1(output6, (IUnknown *)s->device, 0, 1, &format, &s->dupl));
        IDXGIOutput6_Release(output6);
    }
    if (SUCCEEDED(hr) && !s->is_hdr) hr = IDXGIOutput1_DuplicateOutput(output1, (IUnknown *)s->device, &s->dupl);
    if (SUCCEEDED(hr)) {
        uint32_t w = (uint32_t)(desc.DesktopCoordinates.right - desc.DesktopCoordinates.left);
        uint32_t h = (uint32_t)(desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top);
        EnterCriticalSection(&s->lock);
        if (!s->staging || w != s->width || h != s->height) {
            hr = create_staging(s, w, h);
            s->width = w;
            s->height = h;
            s->has_frame = 0;
            tell_all(s);
        }
        s->origin_x = desc.DesktopCoordinates.left;
        s->origin_y = desc.DesktopCoordinates.top;
        LeaveCriticalSection(&s->lock);
        s->whole = 1;
        if (FAILED(hr)) release_duplication(s);
    }
    if (FAILED(hr) && log_error) {
        fprintf(stderr, "blood-rdp-server: cannot capture the screen: %s (0x%08lx)\n", refusal(hr), (unsigned long)hr);
    }
    if (output1) IDXGIOutput1_Release(output1);
    if (output) IDXGIOutput_Release(output);
    if (adapter) IDXGIAdapter_Release(adapter);
    if (device) IDXGIDevice_Release(device);
    return hr;
}

static uint32_t premultiply(uint32_t argb) {
    uint32_t a = argb >> 24;
    if (a == 255) return argb;
    if (a == 0) return 0;
    uint32_t r = ((argb >> 16 & 255u) * a + 127u) / 255u;
    uint32_t g = ((argb >> 8 & 255u) * a + 127u) / 255u;
    uint32_t b = ((argb & 255u) * a + 127u) / 255u;
    return (a << 24) | (r << 16) | (g << 8) | b;
}

/* Converts a DXGI pointer shape into premultiplied 0xAARRGGBB pixels to match `rs_cursor` on Linux. */
static void update_pointer_shape(rs_capture *s, const DXGI_OUTDUPL_POINTER_SHAPE_INFO *info,
                                 const uint8_t *raw, UINT raw_len) {
    uint32_t w = info->Width;
    uint32_t h = info->Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME ? info->Height / 2u : info->Height;
    if (w == 0 || h == 0 || w > 384u || h > 384u) return;
    size_t pixels_n = (size_t)w * (size_t)h;
    if (pixels_n > RS_MAX_POINTER_BYTES / 4u) return;
    if (pixels_n > s->cursor_cap) {
        uint32_t *next = realloc(s->cursor_pixels, pixels_n * 4u);
        if (!next) return;
        s->cursor_pixels = next;
        s->cursor_cap = pixels_n;
    }

    uint32_t pitch = info->Pitch;
    if (info->Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR) {
        if ((size_t)pitch * h > raw_len || pitch < w * 4u) return;
        for (uint32_t y = 0; y < h; y++) {
            const uint32_t *src = (const uint32_t *)(raw + (size_t)y * pitch);
            for (uint32_t x = 0; x < w; x++) {
                s->cursor_pixels[(size_t)y * w + x] = premultiply(src[x]);
            }
        }
    } else if (info->Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) {
        if ((size_t)pitch * info->Height > raw_len || pitch < (w + 7u) / 8u) return;
        for (uint32_t y = 0; y < h; y++) {
            const uint8_t *and_row = raw + (size_t)y * pitch;
            const uint8_t *xor_row = raw + (size_t)(y + h) * pitch;
            for (uint32_t x = 0; x < w; x++) {
                uint8_t mask = (uint8_t)(0x80u >> (x & 7u));
                int a = (and_row[x >> 3] & mask) != 0;
                int xr = (xor_row[x >> 3] & mask) != 0;
                uint32_t px = 0;
                if (!a && !xr) px = 0xFF000000u;
                else if (!a && xr) px = 0xFFFFFFFFu;
                else if (a && xr) px = 0xFF000000u; /* inverted pixels show as black */
                s->cursor_pixels[(size_t)y * w + x] = px;
            }
        }
    } else if (info->Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) {
        if ((size_t)pitch * h > raw_len || pitch < w * 4u) return;
        for (uint32_t y = 0; y < h; y++) {
            const uint32_t *src = (const uint32_t *)(raw + (size_t)y * pitch);
            for (uint32_t x = 0; x < w; x++) {
                uint32_t p = src[x];
                uint32_t rgb = p & 0x00FFFFFFu;
                if ((p >> 24) == 0u) s->cursor_pixels[(size_t)y * w + x] = 0xFF000000u | rgb;
                else if (rgb == 0u) s->cursor_pixels[(size_t)y * w + x] = 0u;
                else s->cursor_pixels[(size_t)y * w + x] = 0xFF000000u;
            }
        }
    } else {
        return;
    }

    s->cursor_w = w;
    s->cursor_h = h;
    s->cursor_hot_x = (uint32_t)info->HotSpot.x;
    s->cursor_hot_y = (uint32_t)info->HotSpot.y;
    s->has_cursor_shape = 1;
    s->cursor_serial++;
}

static void capture_pointer(rs_capture *s, const DXGI_OUTDUPL_FRAME_INFO *info) {
    DXGI_OUTDUPL_POINTER_SHAPE_INFO shape;
    UINT size = 0;
    memset(&shape, 0, sizeof(shape));
    int has_shape = info->PointerShapeBufferSize > 0 &&
        ensure_buf(&s->shape_buf, &s->shape_cap, info->PointerShapeBufferSize, RS_MAX_POINTER_BYTES) &&
        SUCCEEDED(IDXGIOutputDuplication_GetFramePointerShape(s->dupl, (UINT)s->shape_cap, s->shape_buf, &size, &shape));

    EnterCriticalSection(&s->lock);
    uint32_t before = s->cursor_serial;
    /* Without an update, the position and the visibility say nothing. */
    if (info->LastMouseUpdateTime.QuadPart != 0 && s->cursor_hidden != !info->PointerPosition.Visible) {
        s->cursor_hidden = !info->PointerPosition.Visible;
        s->cursor_serial++;
    }
    if (has_shape) update_pointer_shape(s, &shape, s->shape_buf, size);
    if (s->cursor_serial != before) tell_all(s);
    LeaveCriticalSection(&s->lock);
}

static size_t add_rect(rs_rect *rects, size_t count, RECT r, uint32_t width, uint32_t height) {
    rs_rect c;
    if (!clip_rect(r, width, height, &c)) return count;
    if (count < RS_MAX_PENDING) {
        rects[count] = c;
        return count + 1;
    }
    join_rect(&rects[RS_MAX_PENDING - 1], c);
    return count;
}

/* What changed in the frame, or the whole if that cannot be told. Moved parts count as changed. */
static size_t changed_rects(rs_capture *s, const DXGI_OUTDUPL_FRAME_INFO *info, rs_rect *rects) {
    size_t count = 0;
    UINT bytes = 0;
    int known = !s->whole && ensure_buf(&s->meta_buf, &s->meta_cap, info->TotalMetadataBufferSize, RS_MAX_META);
    if (known && info->TotalMetadataBufferSize == 0) return 0;
    if (known) {
        DXGI_OUTDUPL_MOVE_RECT *moves = (DXGI_OUTDUPL_MOVE_RECT *)s->meta_buf;
        known = SUCCEEDED(IDXGIOutputDuplication_GetFrameMoveRects(s->dupl, (UINT)s->meta_cap, moves, &bytes));
        for (size_t i = 0; known && i < bytes / sizeof(*moves); i++) {
            count = add_rect(rects, count, moves[i].DestinationRect, s->width, s->height);
        }
    }
    if (known) {
        RECT *dirty = (RECT *)s->meta_buf;
        known = SUCCEEDED(IDXGIOutputDuplication_GetFrameDirtyRects(s->dupl, (UINT)s->meta_cap, dirty, &bytes));
        for (size_t i = 0; known && i < bytes / sizeof(*dirty); i++) {
            count = add_rect(rects, count, dirty[i], s->width, s->height);
        }
    }
    if (known) return count;
    rects[0] = (rs_rect){0, 0, s->width, s->height};
    return 1;
}

static void capture_desktop(rs_capture *s, IDXGIResource *res, const DXGI_OUTDUPL_FRAME_INFO *info) {
    ID3D11Texture2D *frame = NULL;
    if (FAILED(IDXGIResource_QueryInterface(res, &RS_IID_ID3D11Texture2D, (void **)&frame))) return;
    D3D11_TEXTURE2D_DESC desc;
    ID3D11Texture2D_GetDesc(frame, &desc);
    rs_rect rects[RS_MAX_PENDING];
    size_t count = 0;
    /* Another size means that the monitor just changed, and the next AcquireNextFrame says so. */
    const DXGI_FORMAT format = s->is_hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
    if (desc.Format == format && desc.Width == s->width && desc.Height == s->height) {
        count = changed_rects(s, info, rects);
    }
    if (count > 0 && s->is_hdr && !draw_plain(s, frame)) count = 0;
    if (count > 0) {
        EnterCriticalSection(&s->lock);
        unmap_staging(s);
        for (size_t i = 0; i < count; i++) {
            rs_rect r = rects[i];
            D3D11_BOX box = {r.x, r.y, 0, r.x + r.w, r.y + r.h, 1};
            ID3D11DeviceContext_CopySubresourceRegion(s->ctx, (ID3D11Resource *)s->staging, 0, r.x, r.y, 0,
                                                      (ID3D11Resource *)(s->is_hdr ? s->plain : frame), 0, &box);
            for (rs_screen *v = s->screens; v; v = v->next) add_pending(v, r);
        }
        map_staging(s);
        s->has_frame = s->pixels != NULL;
        tell_all(s);
        LeaveCriticalSection(&s->lock);
        /* A frame that only brings the pointer may come first, with no image yet. */
        s->whole = info->LastPresentTime.QuadPart == 0 || !s->has_frame;
    }
    ID3D11Texture2D_Release(frame);
}

static DWORD WINAPI capture_thread(LPVOID param) {
    rs_capture *s = (rs_capture *)param;
    DWORD pause = 0;
    int told = 0;
    while (WaitForSingleObject(s->stop, pause) == WAIT_TIMEOUT) {
        if (!s->dupl) {
            /* Windows refuses while the screen is locked or asks for an administrator, and does not
             * tell when that ends. */
            HRESULT hr = open_duplication(s, !told);
            if (FAILED(hr)) {
                told = 1;
                pause = pause == 0 ? RS_REOPEN_MIN_MS : pause * 2u > RS_REOPEN_MAX_MS ? RS_REOPEN_MAX_MS : pause * 2u;
                if (FAILED(ID3D11Device_GetDeviceRemovedReason(s->device))) {
                    EnterCriticalSection(&s->lock);
                    s->lost = 1;
                    tell_all(s);
                    LeaveCriticalSection(&s->lock);
                    return 0;
                }
                continue;
            }
            pause = 0;
            told = 0;
        }
        DXGI_OUTDUPL_FRAME_INFO info;
        IDXGIResource *res = NULL;
        memset(&info, 0, sizeof(info));
        HRESULT hr = IDXGIOutputDuplication_AcquireNextFrame(s->dupl, RS_ACQUIRE_TIMEOUT_MS, &info, &res);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) continue;
        if (FAILED(hr)) {
            release_duplication(s);
            continue;
        }
        capture_pointer(s, &info);
        if (res && (info.LastPresentTime.QuadPart != 0 || s->whole)) capture_desktop(s, res, &info);
        if (res) IDXGIResource_Release(res);
        IDXGIOutputDuplication_ReleaseFrame(s->dupl);
    }
    return 0;
}

static void capture_close(rs_capture *s) {
    if (s->thread) {
        SetEvent(s->stop);
        WaitForSingleObject(s->thread, INFINITE);
        CloseHandle(s->thread);
    }
    release_duplication(s);
    unmap_staging(s);
    release_plain(s);
    if (s->cover) ID3D11VertexShader_Release(s->cover);
    if (s->flatten) ID3D11PixelShader_Release(s->flatten);
    if (s->staging) ID3D11Texture2D_Release(s->staging);
    if (s->ctx) ID3D11DeviceContext_Release(s->ctx);
    if (s->device) ID3D11Device_Release(s->device);
    if (s->stop) CloseHandle(s->stop);
    free(s->cursor_pixels);
    free(s->meta_buf);
    free(s->shape_buf);
    DeleteCriticalSection(&s->lock);
    free(s);
}

static rs_capture *capture_open(void) {
    rs_capture *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    InitializeCriticalSection(&s->lock);
    s->stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (s->stop && SUCCEEDED(create_device(s)) && SUCCEEDED(open_duplication(s, 1))) {
        s->thread = CreateThread(NULL, 0, capture_thread, s, 0, NULL);
    }
    if (s->thread) return s;
    capture_close(s);
    return NULL;
}

rs_screen *rs_open(const uint8_t *name, size_t n, const uint8_t *cookie, size_t cookies) {
    (void)name; (void)n; (void)cookie; (void)cookies;
    ensure_dpi_aware();
    rs_screen *v = calloc(1, sizeof(*v));
    if (!v) return NULL;
    v->event = CreateEventW(NULL, FALSE, FALSE, NULL);
    AcquireSRWLockExclusive(&rs_shared_lock);
    if (v->event && !rs_shared) rs_shared = capture_open();
    rs_capture *s = v->event ? rs_shared : NULL;
    if (s) {
        v->capture = s;
        EnterCriticalSection(&s->lock);
        v->width = s->width;
        v->height = s->height;
        v->next = s->screens;
        s->screens = v;
        if (s->has_frame) add_whole(v);
        LeaveCriticalSection(&s->lock);
    }
    ReleaseSRWLockExclusive(&rs_shared_lock);
    if (s) return v;
    if (v->event) CloseHandle(v->event);
    free(v);
    return NULL;
}

void rs_close(rs_screen *v) {
    if (!v) return;
    rs_capture *s = v->capture;
    /* The next one may only begin when this capture is gone. */
    AcquireSRWLockExclusive(&rs_shared_lock);
    EnterCriticalSection(&s->lock);
    rs_screen **at = &s->screens;
    while (*at != v) at = &(*at)->next;
    *at = v->next;
    int is_last = !s->screens;
    LeaveCriticalSection(&s->lock);
    if (is_last) {
        capture_close(s);
        rs_shared = NULL;
    }
    ReleaseSRWLockExclusive(&rs_shared_lock);
    CloseHandle(v->event);
    free(v);
}

/* Blood's Poll only takes sockets on Windows. A task calls rs_wait instead. */
int32_t rs_fd(rs_screen *v) { (void)v; return -1; }

int32_t rs_wait(rs_screen *v, int32_t timeout_ms) {
    return WaitForSingleObject(v->event, timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms) == WAIT_OBJECT_0;
}

void rs_wake(rs_screen *v) { SetEvent(v->event); }

uint32_t rs_width(rs_screen *v) { return v->width; }
uint32_t rs_height(rs_screen *v) { return v->height; }

int64_t rs_collect(rs_screen *v, uint32_t *rects, size_t n) {
    rs_capture *s = v->capture;
    size_t room = n / 4u, count = 0;
    int64_t result;
    EnterCriticalSection(&s->lock);
    if (s->lost || room == 0) {
        result = -1;
    } else if (v->width != s->width || v->height != s->height) {
        v->width = s->width;
        v->height = s->height;
        v->pending_count = 0;
        if (s->has_frame) add_whole(v);
        result = -2;
    } else {
        for (size_t i = 0; i < v->pending_count; i++) {
            if (count == room) join_rect((rs_rect *)rects + room - 1, v->pending[i]);
            else ((rs_rect *)rects)[count++] = v->pending[i];
        }
        v->pending_count = 0;
        result = (int64_t)count;
    }
    LeaveCriticalSection(&s->lock);
    return result;
}

/* 0: as before, 1: the one in `pixels`, or none if it has no size, 2: the client's own. */
int32_t rs_cursor(rs_screen *v, uint32_t *head, size_t heads, uint32_t *pixels, size_t count) {
    rs_capture *s = v->capture;
    int32_t result = 0;
    EnterCriticalSection(&s->lock);
    if (heads >= 4u && v->cursor_seen != s->cursor_serial) {
        size_t need = s->cursor_hidden ? 0 : (size_t)s->cursor_w * s->cursor_h;
        v->cursor_seen = s->cursor_serial;
        result = need <= count && (s->cursor_hidden || s->has_cursor_shape) ? 1 : 2;
        if (result == 1) {
            head[0] = s->cursor_hidden ? 0 : s->cursor_w;
            head[1] = s->cursor_hidden ? 0 : s->cursor_h;
            head[2] = s->cursor_hidden ? 0 : s->cursor_hot_x;
            head[3] = s->cursor_hidden ? 0 : s->cursor_hot_y;
            if (need > 0) memcpy(pixels, s->cursor_pixels, need * 4u);
        }
    }
    LeaveCriticalSection(&s->lock);
    return result;
}

int32_t rs_grab(rs_screen *v, const uint32_t *rects, size_t n, uint32_t *pixels, size_t count) {
    rs_capture *s = v->capture;
    if (count < (size_t)v->width * v->height) return -1;
    EnterCriticalSection(&s->lock);
    /* After a change of size there is nothing to copy until the client knows of it. */
    int copies = s->has_frame && v->width == s->width && v->height == s->height;
    for (size_t i = 0; copies && i < n / 4u; i++) {
        const uint32_t *r = rects + i * 4u;
        if ((uint64_t)r[0] + r[2] > s->width || (uint64_t)r[1] + r[3] > s->height) continue;
        for (uint32_t row = r[1]; row < r[1] + r[3]; row++) {
            const uint32_t *in = (const uint32_t *)(s->pixels + (size_t)row * s->pitch) + r[0];
            uint32_t *out = pixels + (size_t)row * s->width + r[0];
            for (uint32_t c = 0; c < r[2]; c++) out[c] = in[c] | 0xFF000000u;
        }
    }
    LeaveCriticalSection(&s->lock);
    return 0;
}

static void send_input_one(const INPUT *in) {
    INPUT copy = *in;
    SendInput(1, &copy, sizeof(INPUT));
}

void rs_key(rs_screen *s, uint32_t code, int32_t down) {
    (void)s;
    INPUT in;
    memset(&in, 0, sizeof(in));
    in.type = INPUT_KEYBOARD;
    in.ki.wScan = (WORD)(code & 0xFFu);
    in.ki.dwFlags = KEYEVENTF_SCANCODE;
    if (code & RS_EXTENDED_BIT) in.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
    if (!down) in.ki.dwFlags |= KEYEVENTF_KEYUP;
    send_input_one(&in);
}

void rs_button(rs_screen *s, uint32_t button, int32_t down) {
    (void)s;
    INPUT in;
    memset(&in, 0, sizeof(in));
    in.type = INPUT_MOUSE;
    switch (button) {
    case 1: in.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP; break;
    case 2: in.mi.dwFlags = down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP; break;
    case 3: in.mi.dwFlags = down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP; break;
    case 8: in.mi.dwFlags = down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP; in.mi.mouseData = XBUTTON1; break;
    case 9: in.mi.dwFlags = down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP; in.mi.mouseData = XBUTTON2; break;
    default: return;
    }
    send_input_one(&in);
}

/* Windows turns this back into pixels by `value * span / 65536` and drops the rest. */
static int32_t abs_coord(int32_t pos, int32_t origin, int32_t span) {
    int64_t at = (int64_t)pos - origin;
    if (span <= 0 || at <= 0) return 0;
    if (at >= span) at = span - 1;
    return (int32_t)((at * 65536 + span - 1) / span);
}

void rs_move(rs_screen *v, int32_t x, int32_t y) {
    EnterCriticalSection(&v->capture->lock);
    int32_t ox = v->capture->origin_x, oy = v->capture->origin_y;
    LeaveCriticalSection(&v->capture->lock);
    int32_t vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    int32_t vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int32_t vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    int32_t vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    INPUT in;
    memset(&in, 0, sizeof(in));
    in.type = INPUT_MOUSE;
    in.mi.dx = abs_coord(x + ox, vx, vw);
    in.mi.dy = abs_coord(y + oy, vy, vh);
    in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    send_input_one(&in);
}

void rs_wheel(rs_screen *s, int32_t delta, int32_t horizontal) {
    (void)s;
    INPUT in;
    memset(&in, 0, sizeof(in));
    in.type = INPUT_MOUSE;
    in.mi.dwFlags = horizontal ? MOUSEEVENTF_HWHEEL : MOUSEEVENTF_WHEEL;
    in.mi.mouseData = (DWORD)delta;
    send_input_one(&in);
}

static void tap_vk(WORD vk) {
    INPUT both[2];
    memset(both, 0, sizeof(both));
    both[0].type = INPUT_KEYBOARD;
    both[0].ki.wVk = vk;
    both[1].type = INPUT_KEYBOARD;
    both[1].ki.wVk = vk;
    both[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(2, both, sizeof(INPUT));
}

void rs_locks(rs_screen *s, int32_t num, int32_t caps) {
    (void)s;
    if (((GetKeyState(VK_NUMLOCK) & 1) != 0) != (num != 0)) tap_vk(VK_NUMLOCK);
    if (((GetKeyState(VK_CAPITAL) & 1) != 0) != (caps != 0)) tap_vk(VK_CAPITAL);
}

void rs_unicode(rs_screen *s, uint32_t unit) {
    (void)s;
    INPUT both[2];
    memset(both, 0, sizeof(both));
    both[0].type = INPUT_KEYBOARD;
    both[0].ki.wScan = (WORD)(unit & 0xFFFFu);
    both[0].ki.dwFlags = KEYEVENTF_UNICODE;
    both[1].type = INPUT_KEYBOARD;
    both[1].ki.wScan = (WORD)(unit & 0xFFFFu);
    both[1].ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
    SendInput(2, both, sizeof(INPUT));
}

void rs_flush(rs_screen *s) { (void)s; }
