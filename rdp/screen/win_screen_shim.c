/* Captures the primary Windows monitor with DXGI Desktop Duplication on Direct3D 11 and plays input
 * with SendInput.
 *
 * DXGI has no waitable handle for frame changes, so one capture thread blocks in AcquireNextFrame
 * and signals an auto-reset event whenever dirty rectangles, pointer state, or a resize arrive.
 * Only changed rectangles are copied to the staging texture and out into the caller's framebuffer.
 * No mutable global state is kept, so a future service can share the winlogon desktop per session. */
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef DXGI_ERROR_ACCESS_LOST
#define DXGI_ERROR_ACCESS_LOST ((HRESULT)0x887A0026L)
#endif
#ifndef DXGI_ERROR_WAIT_TIMEOUT
#define DXGI_ERROR_WAIT_TIMEOUT ((HRESULT)0x887A0027L)
#endif
#ifndef DXGI_ERROR_INVALID_CALL
#define DXGI_ERROR_INVALID_CALL ((HRESULT)0x887A0001L)
#endif
#ifndef DXGI_ERROR_UNSUPPORTED
#define DXGI_ERROR_UNSUPPORTED ((HRESULT)0x887A0004L)
#endif
#ifndef DXGI_ERROR_SESSION_DISCONNECTED
#define DXGI_ERROR_SESSION_DISCONNECTED ((HRESULT)0x887A0028L)
#endif
#ifndef MOUSEEVENTF_HWHEEL
#define MOUSEEVENTF_HWHEEL 0x01000
#endif
#ifndef MOUSEEVENTF_VIRTUALDESK
#define MOUSEEVENTF_VIRTUALDESK 0x4000
#endif
#ifndef KEYEVENTF_UNICODE
#define KEYEVENTF_UNICODE 0x0004
#endif
#ifndef KEYEVENTF_SCANCODE
#define KEYEVENTF_SCANCODE 0x0008
#endif
#ifndef KEYEVENTF_EXTENDEDKEY
#define KEYEVENTF_EXTENDEDKEY 0x0001
#endif
#ifndef KEYEVENTF_KEYUP
#define KEYEVENTF_KEYUP 0x0002
#endif

static const GUID RS_IID_IDXGIDevice = {
    0x54ec77fa, 0x1377, 0x44e6, {0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c}};
static const GUID RS_IID_IDXGIOutput1 = {
    0x00cddea8, 0x939b, 0x4b83, {0xa3, 0x40, 0xa6, 0x85, 0x22, 0x66, 0x66, 0xcc}};
static const GUID RS_IID_ID3D11Texture2D = {
    0x6f15aaf2, 0xd208, 0x4e89, {0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c}};

enum {
    RS_MAX_PENDING = 256,
    RS_MAX_META = 16u * 1024u * 1024u,
    RS_MAX_POINTER_BYTES = 384u * 384u * 4u,
    /* AcquireNextFrame has no cancel call, so this timeout only lets shutdown notice `stop`. */
    RS_ACQUIRE_TIMEOUT_MS = 250,
    RS_REOPEN_MIN_MS = 50,
    RS_REOPEN_MAX_MS = 500,
    RS_EXTENDED_BIT = 0x100
};

typedef struct rs_rect {
    uint32_t x, y, w, h;
} rs_rect;

typedef struct rs_screen {
    CRITICAL_SECTION lock;
    HANDLE event;       /* signaled for Blood waiter when changes, cursor, resize or wake arrive */
    HANDLE stop_event;  /* signaled by rs_close to wake backoff waits */
    HANDLE thread;
    volatile LONG stop;
    volatile LONG fatal;

    ID3D11Device *device;
    ID3D11DeviceContext *ctx;
    IDXGIOutputDuplication *dupl;
    ID3D11Texture2D *staging;

    uint32_t width, height;
    int32_t origin_x, origin_y; /* top-left of the primary monitor on the virtual desktop */
    int full_copy_needed;
    int resized;
    uint32_t new_width, new_height;
    int32_t new_origin_x, new_origin_y;

    /* Pending dirty rects waiting for rs_collect (protected by `lock`). */
    rs_rect pending[RS_MAX_PENDING];
    size_t pending_count;
    int has_frame;

    /* Pointer shape and position from DXGI (protected by `lock`). */
    int cursor_dirty;
    int cursor_visible;
    int cursor_hidden_sent;
    int32_t cursor_x, cursor_y;
    uint32_t cursor_w, cursor_h, cursor_hot_x, cursor_hot_y;
    uint32_t *cursor_pixels;
    size_t cursor_cap;
    int has_cursor_shape;

    /* Scratch buffers owned only by the capture thread. */
    uint8_t *meta_buf;
    size_t meta_cap;
    uint8_t *shape_buf;
    size_t shape_cap;
} rs_screen;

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

static void add_pending(rs_screen *s, rs_rect r) {
    if (r.w == 0 || r.h == 0) return;
    if (s->pending_count < RS_MAX_PENDING) {
        s->pending[s->pending_count++] = r;
    } else {
        join_rect(&s->pending[RS_MAX_PENDING - 1], r);
    }
}

/* Lets a future service running outside the interactive desktop follow switches onto Winlogon.
 * For an ordinary user session on Default this is a harmless no-op when access is denied. */
static void try_attach_input_desktop(void) {
    HDESK desk = OpenInputDesktop(0, FALSE, GENERIC_ALL);
    if (!desk) return;
    SetThreadDesktop(desk);
    CloseDesktop(desk);
}

static int create_staging(rs_screen *s, uint32_t width, uint32_t height) {
    if (s->staging) {
        ID3D11Texture2D_Release(s->staging);
        s->staging = NULL;
    }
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
    HRESULT hr = ID3D11Device_CreateTexture2D(s->device, &desc, NULL, &s->staging);
    if (FAILED(hr)) {
        fprintf(stderr, "blood-rdp-server: cannot create D3D11 staging texture (0x%08lx)\n", (unsigned long)hr);
        return -1;
    }
    return 0;
}

static HRESULT create_device(rs_screen *s) {
    static const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
    };
    D3D_FEATURE_LEVEL got;
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, levels,
                                   (UINT)(sizeof(levels) / sizeof(levels[0])), D3D11_SDK_VERSION,
                                   &s->device, &got, &s->ctx);
    if (FAILED(hr)) {
        fprintf(stderr, "blood-rdp-server: D3D11CreateDevice failed (0x%08lx)\n", (unsigned long)hr);
    }
    return hr;
}

static void release_duplication(rs_screen *s) {
    if (s->dupl) {
        IDXGIOutputDuplication_Release(s->dupl);
        s->dupl = NULL;
    }
}

/* Finds the primary monitor (the output whose desktop coordinates include (0,0), else output 0)
 * and opens DXGI Desktop Duplication on it. */
static HRESULT open_duplication(rs_screen *s, uint32_t *out_w, uint32_t *out_h,
                                int32_t *out_ox, int32_t *out_oy, int log_error) {
    release_duplication(s);
    IDXGIDevice *dxgi_dev = NULL;
    IDXGIAdapter *adapter = NULL;
    IDXGIOutput *chosen = NULL;
    IDXGIOutput1 *output1 = NULL;
    HRESULT hr = ID3D11Device_QueryInterface(s->device, &RS_IID_IDXGIDevice, (void **)&dxgi_dev);
    if (FAILED(hr)) goto done;
    hr = IDXGIDevice_GetAdapter(dxgi_dev, &adapter);
    if (FAILED(hr)) goto done;

    IDXGIOutput *fallback = NULL;
    DXGI_OUTPUT_DESC chosen_desc;
    memset(&chosen_desc, 0, sizeof(chosen_desc));
    for (UINT i = 0;; i++) {
        IDXGIOutput *out = NULL;
        HRESULT ehr = IDXGIAdapter_EnumOutputs(adapter, i, &out);
        if (FAILED(ehr)) break;
        DXGI_OUTPUT_DESC d;
        memset(&d, 0, sizeof(d));
        if (SUCCEEDED(IDXGIOutput_GetDesc(out, &d)) && d.AttachedToDesktop) {
            if (!fallback) {
                fallback = out;
                IDXGIOutput_AddRef(fallback);
                chosen_desc = d;
            }
            if (d.DesktopCoordinates.left <= 0 && d.DesktopCoordinates.right > 0 &&
                d.DesktopCoordinates.top <= 0 && d.DesktopCoordinates.bottom > 0) {
                chosen = out;
                chosen_desc = d;
                break;
            }
        }
        IDXGIOutput_Release(out);
    }
    if (!chosen) {
        if (!fallback) {
            hr = DXGI_ERROR_UNSUPPORTED;
            if (log_error) fprintf(stderr, "blood-rdp-server: no attached desktop output found for DXGI capture\n");
            goto done;
        }
        chosen = fallback;
        fallback = NULL;
    }
    if (fallback) IDXGIOutput_Release(fallback);

    hr = IDXGIOutput_QueryInterface(chosen, &RS_IID_IDXGIOutput1, (void **)&output1);
    if (FAILED(hr)) goto done;

    hr = IDXGIOutput1_DuplicateOutput(output1, (IUnknown *)s->device, &s->dupl);
    if (FAILED(hr)) {
        if (log_error) {
            const char *why = "unknown error";
            if (hr == E_ACCESSDENIED) why = "access denied (secure desktop or lock screen active)";
            else if (hr == DXGI_ERROR_UNSUPPORTED) why = "unsupported display mode or GPU configuration";
            else if (hr == DXGI_ERROR_NOT_CURRENTLY_AVAILABLE) why = "maximum number of duplication clients reached";
            else if (hr == DXGI_ERROR_SESSION_DISCONNECTED) why = "session is disconnected";
            fprintf(stderr, "blood-rdp-server: DXGI DuplicateOutput refused: %s (0x%08lx)\n", why, (unsigned long)hr);
        }
        goto done;
    }

    int32_t w = chosen_desc.DesktopCoordinates.right - chosen_desc.DesktopCoordinates.left;
    int32_t h = chosen_desc.DesktopCoordinates.bottom - chosen_desc.DesktopCoordinates.top;
    if (w <= 0 || h <= 0) {
        release_duplication(s);
        hr = DXGI_ERROR_UNSUPPORTED;
        goto done;
    }
    *out_w = (uint32_t)w;
    *out_h = (uint32_t)h;
    *out_ox = chosen_desc.DesktopCoordinates.left;
    *out_oy = chosen_desc.DesktopCoordinates.top;
    s->full_copy_needed = 1;
    hr = S_OK;

done:
    if (output1) IDXGIOutput1_Release(output1);
    if (chosen) IDXGIOutput_Release(chosen);
    if (adapter) IDXGIAdapter_Release(adapter);
    if (dxgi_dev) IDXGIDevice_Release(dxgi_dev);
    return hr;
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
static void update_pointer_shape(rs_screen *s, const DXGI_OUTDUPL_POINTER_SHAPE_INFO *info,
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
    s->cursor_dirty = 1;
}

static void capture_pointer(rs_screen *s, const DXGI_OUTDUPL_FRAME_INFO *info) {
    int changed = 0;
    /* PointerPosition is only meaningful when LastMouseUpdateTime is non-zero. */
    if (info->LastMouseUpdateTime.QuadPart != 0) {
        EnterCriticalSection(&s->lock);
        s->cursor_x = info->PointerPosition.Position.x;
        s->cursor_y = info->PointerPosition.Position.y;
        int vis = info->PointerPosition.Visible ? 1 : 0;
        if (vis != s->cursor_visible) {
            s->cursor_visible = vis;
            s->cursor_dirty = 1;
            changed = 1;
        }
        LeaveCriticalSection(&s->lock);
    }

    if (info->PointerShapeBufferSize > 0 &&
        ensure_buf(&s->shape_buf, &s->shape_cap, info->PointerShapeBufferSize, RS_MAX_POINTER_BYTES)) {
        UINT required = 0;
        DXGI_OUTDUPL_POINTER_SHAPE_INFO sinfo;
        memset(&sinfo, 0, sizeof(sinfo));
        HRESULT hr = IDXGIOutputDuplication_GetFramePointerShape(
            s->dupl, info->PointerShapeBufferSize, s->shape_buf, &required, &sinfo);
        if (SUCCEEDED(hr) && required <= s->shape_cap) {
            EnterCriticalSection(&s->lock);
            update_pointer_shape(s, &sinfo, s->shape_buf, required);
            changed = 1;
            LeaveCriticalSection(&s->lock);
        }
    }
    if (changed) SetEvent(s->event);
}

static void capture_desktop(rs_screen *s, IDXGIResource *res, const DXGI_OUTDUPL_FRAME_INFO *info) {
    ID3D11Texture2D *frame_tex = NULL;
    HRESULT hr = IDXGIResource_QueryInterface(res, &RS_IID_ID3D11Texture2D, (void **)&frame_tex);
    if (FAILED(hr) || !frame_tex) return;

    D3D11_TEXTURE2D_DESC fdesc;
    ID3D11Texture2D_GetDesc(frame_tex, &fdesc);
    if (fdesc.Format != DXGI_FORMAT_B8G8R8A8_UNORM || fdesc.Width != s->width || fdesc.Height != s->height) {
        ID3D11Texture2D_Release(frame_tex);
        return;
    }

    rs_rect local_rects[RS_MAX_PENDING];
    size_t local_count = 0;
    int full = s->full_copy_needed;

    if (!full && info->TotalMetadataBufferSize > 0 &&
        ensure_buf(&s->meta_buf, &s->meta_cap, info->TotalMetadataBufferSize, RS_MAX_META)) {
        UINT move_bytes = 0;
        hr = IDXGIOutputDuplication_GetFrameMoveRects(
            s->dupl, (UINT)s->meta_cap, (DXGI_OUTDUPL_MOVE_RECT *)s->meta_buf, &move_bytes);
        if (SUCCEEDED(hr)) {
            size_t moves = move_bytes / sizeof(DXGI_OUTDUPL_MOVE_RECT);
            const DXGI_OUTDUPL_MOVE_RECT *mr = (const DXGI_OUTDUPL_MOVE_RECT *)s->meta_buf;
            for (size_t i = 0; i < moves; i++) {
                rs_rect c;
                if (!clip_rect(mr[i].DestinationRect, s->width, s->height, &c)) continue;
                if (local_count < RS_MAX_PENDING) local_rects[local_count++] = c;
                else join_rect(&local_rects[RS_MAX_PENDING - 1], c);
            }
        }
        UINT dirty_bytes = 0;
        hr = IDXGIOutputDuplication_GetFrameDirtyRects(
            s->dupl, (UINT)s->meta_cap, (RECT *)s->meta_buf, &dirty_bytes);
        if (SUCCEEDED(hr)) {
            size_t dirties = dirty_bytes / sizeof(RECT);
            const RECT *dr = (const RECT *)s->meta_buf;
            for (size_t i = 0; i < dirties; i++) {
                rs_rect c;
                if (!clip_rect(dr[i], s->width, s->height, &c)) continue;
                if (local_count < RS_MAX_PENDING) local_rects[local_count++] = c;
                else join_rect(&local_rects[RS_MAX_PENDING - 1], c);
            }
        }
    }

    if (!full && local_count == 0) {
        ID3D11Texture2D_Release(frame_tex);
        return;
    }

    EnterCriticalSection(&s->lock);
    if (s->staging) {
        if (full) {
            ID3D11DeviceContext_CopyResource(s->ctx, (ID3D11Resource *)s->staging,
                                             (ID3D11Resource *)frame_tex);
            rs_rect whole = {0, 0, s->width, s->height};
            add_pending(s, whole);
            s->full_copy_needed = 0;
        } else {
            for (size_t i = 0; i < local_count; i++) {
                rs_rect r = local_rects[i];
                D3D11_BOX box = {r.x, r.y, 0, r.x + r.w, r.y + r.h, 1};
                ID3D11DeviceContext_CopySubresourceRegion(
                    s->ctx, (ID3D11Resource *)s->staging, 0, r.x, r.y, 0,
                    (ID3D11Resource *)frame_tex, 0, &box);
                add_pending(s, r);
            }
        }
        s->has_frame = 1;
    }
    LeaveCriticalSection(&s->lock);

    ID3D11Texture2D_Release(frame_tex);
    SetEvent(s->event);
}

static DWORD WINAPI capture_thread(LPVOID param) {
    rs_screen *s = (rs_screen *)param;
    DWORD backoff_ms = RS_REOPEN_MIN_MS;
    int logged_loss = 0;

    while (!InterlockedCompareExchange(&s->stop, 0, 0)) {
        if (!s->dupl) {
            /* While the secure desktop (UAC / lock screen) is active, DuplicateOutput refuses with
             * E_ACCESSDENIED. Wait on stop_event with bounded backoff and keep the session alive. */
            try_attach_input_desktop();
            uint32_t w = 0, h = 0;
            int32_t ox = 0, oy = 0;
            HRESULT hr = open_duplication(s, &w, &h, &ox, &oy, !logged_loss);
            if (FAILED(hr)) {
                logged_loss = 1;
                WaitForSingleObject(s->stop_event, backoff_ms);
                backoff_ms = backoff_ms * 2u;
                if (backoff_ms > RS_REOPEN_MAX_MS) backoff_ms = RS_REOPEN_MAX_MS;
                continue;
            }
            backoff_ms = RS_REOPEN_MIN_MS;
            logged_loss = 0;
            EnterCriticalSection(&s->lock);
            if (w != s->width || h != s->height) {
                s->new_width = w;
                s->new_height = h;
                s->new_origin_x = ox;
                s->new_origin_y = oy;
                s->resized = 1;
                SetEvent(s->event);
            } else {
                s->origin_x = ox;
                s->origin_y = oy;
            }
            LeaveCriticalSection(&s->lock);
        }

        DXGI_OUTDUPL_FRAME_INFO info;
        IDXGIResource *res = NULL;
        memset(&info, 0, sizeof(info));
        HRESULT hr = IDXGIOutputDuplication_AcquireNextFrame(s->dupl, RS_ACQUIRE_TIMEOUT_MS, &info, &res);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
            continue;
        }
        if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_INVALID_CALL || hr == E_ACCESSDENIED ||
            hr == DXGI_ERROR_SESSION_DISCONNECTED) {
            release_duplication(s);
            continue;
        }
        if (FAILED(hr)) {
            release_duplication(s);
            WaitForSingleObject(s->stop_event, RS_REOPEN_MIN_MS);
            continue;
        }

        capture_pointer(s, &info);
        if (res && (info.LastPresentTime.QuadPart != 0 || s->full_copy_needed)) {
            capture_desktop(s, res, &info);
        }
        if (res) IDXGIResource_Release(res);
        IDXGIOutputDuplication_ReleaseFrame(s->dupl);
    }

    release_duplication(s);
    return 0;
}

rs_screen *rs_open(const uint8_t *name, size_t n, const uint8_t *cookie, size_t cookies) {
    (void)name; (void)n; (void)cookie; (void)cookies;
    ensure_dpi_aware();

    rs_screen *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    InitializeCriticalSection(&s->lock);
    s->event = CreateEventW(NULL, FALSE, FALSE, NULL);
    s->stop_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    s->cursor_visible = 1;
    if (!s->event || !s->stop_event) goto fail;

    if (FAILED(create_device(s))) goto fail;
    if (FAILED(open_duplication(s, &s->width, &s->height, &s->origin_x, &s->origin_y, 1))) goto fail;
    if (create_staging(s, s->width, s->height) != 0) goto fail;

    s->thread = CreateThread(NULL, 0, capture_thread, s, 0, NULL);
    if (!s->thread) goto fail;
    return s;

fail:
    if (s->thread) {
        InterlockedExchange(&s->stop, 1);
        SetEvent(s->stop_event);
        WaitForSingleObject(s->thread, INFINITE);
        CloseHandle(s->thread);
    }
    release_duplication(s);
    if (s->staging) ID3D11Texture2D_Release(s->staging);
    if (s->ctx) ID3D11DeviceContext_Release(s->ctx);
    if (s->device) ID3D11Device_Release(s->device);
    if (s->event) CloseHandle(s->event);
    if (s->stop_event) CloseHandle(s->stop_event);
    free(s->cursor_pixels);
    free(s->meta_buf);
    free(s->shape_buf);
    DeleteCriticalSection(&s->lock);
    free(s);
    return NULL;
}

void rs_close(rs_screen *s) {
    if (!s) return;
    InterlockedExchange(&s->stop, 1);
    SetEvent(s->stop_event);
    SetEvent(s->event);
    if (s->thread) {
        WaitForSingleObject(s->thread, INFINITE);
        CloseHandle(s->thread);
    }
    release_duplication(s);
    if (s->staging) ID3D11Texture2D_Release(s->staging);
    if (s->ctx) ID3D11DeviceContext_Release(s->ctx);
    if (s->device) ID3D11Device_Release(s->device);
    if (s->event) CloseHandle(s->event);
    if (s->stop_event) CloseHandle(s->stop_event);
    free(s->cursor_pixels);
    free(s->meta_buf);
    free(s->shape_buf);
    DeleteCriticalSection(&s->lock);
    free(s);
}

/* Windows cannot register a Win32 HANDLE in Blood's socket-only Poll; use rs_wait instead. */
int32_t rs_fd(rs_screen *s) { (void)s; return -1; }

int32_t rs_wait(rs_screen *s, int32_t timeout_ms) {
    if (!s || InterlockedCompareExchange(&s->stop, 0, 0)) return -1;
    DWORD ms = timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms;
    DWORD r = WaitForSingleObject(s->event, ms);
    if (InterlockedCompareExchange(&s->stop, 0, 0)) return -1;
    return r == WAIT_OBJECT_0 ? 1 : 0;
}

void rs_wake(rs_screen *s) {
    if (s && s->event) SetEvent(s->event);
}

uint32_t rs_width(rs_screen *s) {
    if (!s) return 0;
    EnterCriticalSection(&s->lock);
    uint32_t w = s->width;
    LeaveCriticalSection(&s->lock);
    return w;
}

uint32_t rs_height(rs_screen *s) {
    if (!s) return 0;
    EnterCriticalSection(&s->lock);
    uint32_t h = s->height;
    LeaveCriticalSection(&s->lock);
    return h;
}

int64_t rs_collect(rs_screen *s, uint32_t *rects, size_t n) {
    if (!s || InterlockedCompareExchange(&s->fatal, 0, 0)) return -1;
    size_t room = n / 4u;
    EnterCriticalSection(&s->lock);
    if (s->resized) {
        uint32_t nw = s->new_width, nh = s->new_height;
        int32_t nox = s->new_origin_x, noy = s->new_origin_y;
        s->resized = 0;
        s->pending_count = 0;
        s->has_frame = 0;
        if (create_staging(s, nw, nh) != 0) {
            LeaveCriticalSection(&s->lock);
            return -1;
        }
        s->width = nw;
        s->height = nh;
        s->origin_x = nox;
        s->origin_y = noy;
        s->full_copy_needed = 1;
        LeaveCriticalSection(&s->lock);
        return -2;
    }
    size_t count = 0;
    for (size_t i = 0; i < s->pending_count; i++) {
        rs_rect r = s->pending[i];
        if (count < room) {
            uint32_t *out = rects + count++ * 4u;
            out[0] = r.x; out[1] = r.y; out[2] = r.w; out[3] = r.h;
        } else if (room > 0) {
            rs_rect last = {rects[(room - 1) * 4u], rects[(room - 1) * 4u + 1],
                            rects[(room - 1) * 4u + 2], rects[(room - 1) * 4u + 3]};
            join_rect(&last, r);
            rects[(room - 1) * 4u] = last.x;
            rects[(room - 1) * 4u + 1] = last.y;
            rects[(room - 1) * 4u + 2] = last.w;
            rects[(room - 1) * 4u + 3] = last.h;
        }
    }
    s->pending_count = 0;
    LeaveCriticalSection(&s->lock);
    return (int64_t)count;
}

int32_t rs_cursor(rs_screen *s, uint32_t *head, size_t heads, uint32_t *pixels, size_t count) {
    if (!s || heads < 4u) return 0;
    int32_t result = 0;
    EnterCriticalSection(&s->lock);
    if (!s->cursor_dirty) {
        LeaveCriticalSection(&s->lock);
        return 0;
    }
    s->cursor_dirty = 0;
    if (!s->cursor_visible) {
        head[0] = 0; head[1] = 0; head[2] = 0; head[3] = 0;
        s->cursor_hidden_sent = 1;
        result = 1;
    } else if (s->has_cursor_shape) {
        size_t need = (size_t)s->cursor_w * (size_t)s->cursor_h;
        if (need <= count) {
            head[0] = s->cursor_w;
            head[1] = s->cursor_h;
            head[2] = s->cursor_hot_x;
            head[3] = s->cursor_hot_y;
            memcpy(pixels, s->cursor_pixels, need * 4u);
            s->cursor_hidden_sent = 0;
            result = 1;
        } else {
            result = 2;
        }
    } else if (s->cursor_hidden_sent) {
        s->cursor_hidden_sent = 0;
        result = 2;
    }
    LeaveCriticalSection(&s->lock);
    return result;
}

int32_t rs_grab(rs_screen *s, const uint32_t *rects, size_t n, uint32_t *pixels, size_t count) {
    if (!s) return -1;
    EnterCriticalSection(&s->lock);
    if (!s->staging || count < (size_t)s->width * (size_t)s->height) {
        LeaveCriticalSection(&s->lock);
        return -1;
    }
    if (!s->has_frame) {
        /* Secure desktop is active or no frame arrived yet: keep the session alive. */
        LeaveCriticalSection(&s->lock);
        return 0;
    }
    D3D11_MAPPED_SUBRESOURCE map;
    memset(&map, 0, sizeof(map));
    HRESULT hr = ID3D11DeviceContext_Map(s->ctx, (ID3D11Resource *)s->staging, 0, D3D11_MAP_READ, 0, &map);
    if (FAILED(hr)) {
        LeaveCriticalSection(&s->lock);
        return 0;
    }
    const uint8_t *base = (const uint8_t *)map.pData;
    for (size_t i = 0; i < n / 4u; i++) {
        const uint32_t *r = rects + i * 4u;
        if ((uint64_t)r[0] + r[2] > s->width || (uint64_t)r[1] + r[3] > s->height) continue;
        for (uint32_t row = 0; row < r[3]; row++) {
            const uint32_t *in = (const uint32_t *)(base + (size_t)(r[1] + row) * map.RowPitch) + r[0];
            uint32_t *out = pixels + (size_t)(r[1] + row) * s->width + r[0];
            for (uint32_t c = 0; c < r[2]; c++) out[c] = in[c] | 0xFF000000u;
        }
    }
    ID3D11DeviceContext_Unmap(s->ctx, (ID3D11Resource *)s->staging, 0);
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

static int32_t abs_coord(int32_t pos, int32_t origin, int32_t span) {
    if (span <= 1) return 0;
    int64_t rel = (int64_t)pos - (int64_t)origin;
    if (rel <= 0) return 0;
    int64_t max_rel = (int64_t)span - 1;
    if (rel >= max_rel) return 65535;
    return (int32_t)((rel * 65535 + max_rel / 2) / max_rel);
}

void rs_move(rs_screen *s, int32_t x, int32_t y) {
    int32_t ox = 0, oy = 0;
    if (s) {
        EnterCriticalSection(&s->lock);
        ox = s->origin_x;
        oy = s->origin_y;
        LeaveCriticalSection(&s->lock);
    }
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
