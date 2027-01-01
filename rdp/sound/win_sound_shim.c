/* Default-output loopback capture over event-driven WASAPI.
 *
 * Windows resamples automatically (AUTOCONVERTPCM) to 44.1 kHz s16le stereo. One refcounted
 * hub thread follows the default render device via IMMNotificationClient and fans out non-silent
 * audio to each client's bounded ring buffer and auto-reset event. No global state is kept. */
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef AUDCLNT_STREAMFLAGS_LOOPBACK
#define AUDCLNT_STREAMFLAGS_LOOPBACK 0x00020000
#endif
#ifndef AUDCLNT_STREAMFLAGS_EVENTCALLBACK
#define AUDCLNT_STREAMFLAGS_EVENTCALLBACK 0x00040000
#endif
#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
#define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000
#endif
#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
#define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM 0x80000000
#endif
#ifndef AUDCLNT_BUFFERFLAGS_SILENT
#define AUDCLNT_BUFFERFLAGS_SILENT 0x2
#endif
#ifndef AUDCLNT_E_DEVICE_INVALIDATED
#define AUDCLNT_E_DEVICE_INVALIDATED ((HRESULT)0x88890004L)
#endif
#ifndef AUDCLNT_S_BUFFER_EMPTY
#define AUDCLNT_S_BUFFER_EMPTY ((HRESULT)0x08890001L)
#endif

static const GUID RP_IID_IUnknown = {
    0x00000000, 0x0000, 0x0000, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
static const GUID RP_CLSID_MMDeviceEnumerator = {
    0xbcde0395, 0xe52f, 0x467c, {0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e}};
static const GUID RP_IID_IMMDeviceEnumerator = {
    0xa95664d2, 0x9614, 0x4f35, {0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6}};
static const GUID RP_IID_IMMNotificationClient = {
    0x7991eec9, 0x7e89, 0x4d85, {0x83, 0x90, 0x6c, 0x70, 0x3c, 0xec, 0x60, 0xc0}};
static const GUID RP_IID_IAudioClient = {
    0x1cb9ad4c, 0xdbfa, 0x4c32, {0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2}};
static const GUID RP_IID_IAudioCaptureClient = {
    0xc8adbd64, 0xe71e, 0x48a0, {0xa4, 0xde, 0x18, 0x5c, 0x39, 0x5c, 0xd3, 0x17}};

#define RP_SAMPLE_RATE 44100u
#define RP_CHANNELS 2u
#define RP_FRAME_BYTES 4u
#define RP_RING_BYTES ((RP_SAMPLE_RATE * RP_FRAME_BYTES * 120u) / 1000u)
#define RP_SILENCE_GRACE_BYTES ((RP_SAMPLE_RATE * RP_FRAME_BYTES * 160u) / 1000u)
#define RP_SILENCE_GRACE_MS 160u
#define RP_BUFFER_DURATION_100NS (40 * 10000) /* 40 ms shared-mode buffer */
#define RP_MAX_LISTENERS 64

typedef struct rp_hub rp_hub;

typedef struct rp_listener {
    rp_hub *hub;
    HANDLE event;
    CRITICAL_SECTION lock;
    volatile LONG stop;
    uint8_t ring[RP_RING_BYTES];
    size_t head;
    size_t len;
    int pending_close;
    int signaled;
} rp_listener;

/* Separate refcounted COM object so IMMDeviceEnumerator can safely hold it until Release. */
typedef struct rp_notify {
    IMMNotificationClient iface;
    LONG refs;
    HANDLE device_event; /* weak reference duplicated with DuplicateHandle */
} rp_notify;

struct rp_hub {
    CRITICAL_SECTION list_lock;
    int refs;
    volatile LONG ready;
    volatile LONG stop;
    int active;
    size_t silence_bytes;

    HANDLE stop_event;
    HANDLE wake_event;
    HANDLE device_event;
    HANDLE audio_event;
    HANDLE thread;

    rp_listener *listeners[RP_MAX_LISTENERS];
    size_t listener_count;
};

static int guid_eq(const GUID *a, const GUID *b) {
    return memcmp(a, b, sizeof(*a)) == 0;
}

static HRESULT STDMETHODCALLTYPE notify_qi(IMMNotificationClient *self, REFIID riid, void **out) {
    if (!out) return E_POINTER;
    if (guid_eq(riid, &RP_IID_IUnknown) || guid_eq(riid, &RP_IID_IMMNotificationClient)) {
        *out = self;
        self->lpVtbl->AddRef(self);
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE notify_addref(IMMNotificationClient *self) {
    rp_notify *n = (rp_notify *)self;
    return (ULONG)InterlockedIncrement(&n->refs);
}

static ULONG STDMETHODCALLTYPE notify_release(IMMNotificationClient *self) {
    rp_notify *n = (rp_notify *)self;
    LONG left = InterlockedDecrement(&n->refs);
    if (left == 0) {
        if (n->device_event) CloseHandle(n->device_event);
        free(n);
    }
    return (ULONG)left;
}

static HRESULT STDMETHODCALLTYPE notify_state(IMMNotificationClient *self, LPCWSTR id, DWORD state) {
    (void)self; (void)id; (void)state;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE notify_added(IMMNotificationClient *self, LPCWSTR id) {
    (void)self; (void)id;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE notify_removed(IMMNotificationClient *self, LPCWSTR id) {
    (void)self; (void)id;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE notify_default(IMMNotificationClient *self, EDataFlow flow, ERole role, LPCWSTR id) {
    (void)id;
    if (flow == eRender && role == eConsole) {
        rp_notify *n = (rp_notify *)self;
        if (n->device_event) SetEvent(n->device_event);
    }
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE notify_prop(IMMNotificationClient *self, LPCWSTR id, const PROPERTYKEY key) {
    (void)self; (void)id; (void)key;
    return S_OK;
}

static const IMMNotificationClientVtbl RP_NOTIFY_VTBL = {
    notify_qi,
    notify_addref,
    notify_release,
    notify_state,
    notify_added,
    notify_removed,
    notify_default,
    notify_prop,
};

static rp_notify *create_notify(HANDLE src_event) {
    HANDLE dup = NULL;
    if (!DuplicateHandle(GetCurrentProcess(), src_event, GetCurrentProcess(), &dup, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
        return NULL;
    }
    rp_notify *n = calloc(1, sizeof(*n));
    if (!n) {
        CloseHandle(dup);
        return NULL;
    }
    n->iface.lpVtbl = (IMMNotificationClientVtbl *)&RP_NOTIFY_VTBL;
    n->refs = 1;
    n->device_event = dup;
    return n;
}

static int is_silence(const uint8_t *data, size_t nbytes) {
    size_t samples = nbytes / 2u;
    const int16_t *s = (const int16_t *)data;
    for (size_t i = 0; i < samples; i++) {
        int32_t v = s[i];
        if (v > 2 || v < -2) return 0;
    }
    return 1;
}

static void listener_push(rp_listener *l, const uint8_t *data, size_t nbytes, int close_now) {
    EnterCriticalSection(&l->lock);
    if (nbytes > 0) {
        if (nbytes >= RP_RING_BYTES) {
            data += nbytes - RP_RING_BYTES;
            nbytes = RP_RING_BYTES;
            l->head = 0;
            l->len = 0;
        } else if (l->len + nbytes > RP_RING_BYTES) {
            size_t drop = l->len + nbytes - RP_RING_BYTES;
            drop -= drop % RP_FRAME_BYTES;
            if (drop < l->len + nbytes - RP_RING_BYTES) drop += RP_FRAME_BYTES;
            if (drop > l->len) drop = l->len;
            l->head = (l->head + drop) % RP_RING_BYTES;
            l->len -= drop;
        }
        size_t tail = (l->head + l->len) % RP_RING_BYTES;
        size_t first = RP_RING_BYTES - tail;
        if (first > nbytes) first = nbytes;
        memcpy(l->ring + tail, data, first);
        if (nbytes > first) memcpy(l->ring, data + first, nbytes - first);
        l->len += nbytes;
    }
    if (close_now) l->pending_close = 1;
    if (!l->signaled && (l->len >= RP_FRAME_BYTES || l->pending_close)) {
        l->signaled = 1;
        SetEvent(l->event);
    }
    LeaveCriticalSection(&l->lock);
}

static void broadcast(rp_hub *h, const uint8_t *data, size_t nbytes, int close_now) {
    EnterCriticalSection(&h->list_lock);
    for (size_t i = 0; i < h->listener_count; i++) {
        listener_push(h->listeners[i], data, nbytes, close_now);
    }
    LeaveCriticalSection(&h->list_lock);
}

static int has_listeners(rp_hub *h) {
    EnterCriticalSection(&h->list_lock);
    int any = h->listener_count > 0;
    LeaveCriticalSection(&h->list_lock);
    return any;
}

static void release_stream(IAudioClient **client, IAudioCaptureClient **capture, int *started) {
    if (*client && *started) {
        IAudioClient_Stop(*client);
        *started = 0;
    }
    if (*capture) {
        IAudioCaptureClient_Release(*capture);
        *capture = NULL;
    }
    if (*client) {
        IAudioClient_Release(*client);
        *client = NULL;
    }
}

static int open_stream(rp_hub *h, IMMDeviceEnumerator *enumerator,
                       IAudioClient **out_client, IAudioCaptureClient **out_capture) {
    IMMDevice *device = NULL;
    IAudioClient *client = NULL;
    IAudioCaptureClient *capture = NULL;

    HRESULT hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(enumerator, eRender, eConsole, &device);
    if (FAILED(hr) || !device) return 0;

    hr = IMMDevice_Activate(device, &RP_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&client);
    IMMDevice_Release(device);
    if (FAILED(hr) || !client) return 0;

    WAVEFORMATEX fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.wFormatTag = WAVE_FORMAT_PCM;
    fmt.nChannels = RP_CHANNELS;
    fmt.nSamplesPerSec = RP_SAMPLE_RATE;
    fmt.wBitsPerSample = 16;
    fmt.nBlockAlign = (WORD)(RP_CHANNELS * 2u);
    fmt.nAvgBytesPerSec = RP_SAMPLE_RATE * fmt.nBlockAlign;

    DWORD flags = AUDCLNT_STREAMFLAGS_LOOPBACK |
                  AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                  AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                  AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;

    hr = IAudioClient_Initialize(client, AUDCLNT_SHAREMODE_SHARED, flags,
                                 RP_BUFFER_DURATION_100NS, 0, &fmt, NULL);
    if (FAILED(hr)) {
        IAudioClient_Release(client);
        return 0;
    }
    hr = IAudioClient_SetEventHandle(client, h->audio_event);
    if (FAILED(hr)) {
        IAudioClient_Release(client);
        return 0;
    }
    hr = IAudioClient_GetService(client, &RP_IID_IAudioCaptureClient, (void **)&capture);
    if (FAILED(hr) || !capture) {
        IAudioClient_Release(client);
        return 0;
    }
    *out_client = client;
    *out_capture = capture;
    return 1;
}

static HRESULT drain_capture(rp_hub *h, IAudioCaptureClient *capture) {
    for (;;) {
        UINT32 packet_frames = 0;
        HRESULT hr = IAudioCaptureClient_GetNextPacketSize(capture, &packet_frames);
        if (FAILED(hr)) return hr;
        if (packet_frames == 0) return S_OK;

        BYTE *data = NULL;
        UINT32 frames = 0;
        DWORD flags = 0;
        hr = IAudioCaptureClient_GetBuffer(capture, &data, &frames, &flags, NULL, NULL);
        if (hr == AUDCLNT_S_BUFFER_EMPTY) return S_OK;
        if (FAILED(hr)) return hr;

        size_t bytes = (size_t)frames * RP_FRAME_BYTES;
        if (bytes > 0 && has_listeners(h)) {
            if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) || !data || is_silence(data, bytes)) {
                if (h->active) {
                    h->silence_bytes += bytes;
                    if (h->silence_bytes < RP_SILENCE_GRACE_BYTES && data && !(flags & AUDCLNT_BUFFERFLAGS_SILENT)) {
                        broadcast(h, data, bytes, 0);
                    } else if (h->silence_bytes >= RP_SILENCE_GRACE_BYTES) {
                        h->active = 0;
                        h->silence_bytes = 0;
                        broadcast(h, NULL, 0, 1);
                    }
                }
            } else {
                h->active = 1;
                h->silence_bytes = 0;
                broadcast(h, data, bytes, 0);
            }
        }
        hr = IAudioCaptureClient_ReleaseBuffer(capture, frames);
        if (FAILED(hr)) return hr;
    }
}

static DWORD WINAPI sound_thread(LPVOID param) {
    rp_hub *h = (rp_hub *)param;
    HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    int need_uninit = (co == S_OK || co == S_FALSE);

    IMMDeviceEnumerator *enumerator = NULL;
    rp_notify *notify = NULL;
    IAudioClient *client = NULL;
    IAudioCaptureClient *capture = NULL;
    int started = 0;

    HRESULT hr = CoCreateInstance(&RP_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL,
                                  &RP_IID_IMMDeviceEnumerator, (void **)&enumerator);
    if (FAILED(hr) || !enumerator) goto exit;

    notify = create_notify(h->device_event);
    if (notify) {
        IMMDeviceEnumerator_RegisterEndpointNotificationCallback(enumerator, &notify->iface);
    }

    HANDLE waits[4] = {h->stop_event, h->device_event, h->wake_event, h->audio_event};

    while (!InterlockedCompareExchange(&h->stop, 0, 0)) {
        if (!client) {
            if (open_stream(h, enumerator, &client, &capture)) {
                InterlockedExchange(&h->ready, 1);
            } else {
                InterlockedExchange(&h->ready, 0);
                /* No output device right now: sleep until stop, device change, or new listener. */
                WaitForMultipleObjects(3, waits, FALSE, INFINITE);
                continue;
            }
        }

        int want = has_listeners(h);
        if (want && !started) {
            if (SUCCEEDED(IAudioClient_Start(client))) {
                started = 1;
            } else {
                release_stream(&client, &capture, &started);
                InterlockedExchange(&h->ready, 0);
                WaitForMultipleObjects(3, waits, FALSE, INFINITE);
                continue;
            }
        } else if (!want && started) {
            IAudioClient_Stop(client);
            started = 0;
            h->active = 0;
            h->silence_bytes = 0;
        }

        /* Sleep indefinitely when idle. Only use the grace timeout while audio is active so
         * WASAPI stopping delivery on silence still triggers SNDC_CLOSE. */
        DWORD timeout = (started && h->active) ? RP_SILENCE_GRACE_MS : INFINITE;
        DWORD count = started ? 4u : 3u;
        DWORD r = WaitForMultipleObjects(count, waits, FALSE, timeout);
        if (r == WAIT_OBJECT_0) {
            break;
        } else if (r == WAIT_OBJECT_0 + 1) {
            if (h->active) {
                h->active = 0;
                h->silence_bytes = 0;
                broadcast(h, NULL, 0, 1);
            }
            release_stream(&client, &capture, &started);
            InterlockedExchange(&h->ready, 0);
        } else if (r == WAIT_OBJECT_0 + 3) {
            HRESULT dhr = drain_capture(h, capture);
            if (dhr == AUDCLNT_E_DEVICE_INVALIDATED || FAILED(dhr)) {
                if (h->active) {
                    h->active = 0;
                    h->silence_bytes = 0;
                    broadcast(h, NULL, 0, 1);
                }
                release_stream(&client, &capture, &started);
                InterlockedExchange(&h->ready, 0);
            }
        } else if (r == WAIT_TIMEOUT && h->active) {
            h->active = 0;
            h->silence_bytes = 0;
            broadcast(h, NULL, 0, 1);
        }
    }

exit:
    release_stream(&client, &capture, &started);
    if (enumerator && notify) {
        IMMDeviceEnumerator_UnregisterEndpointNotificationCallback(enumerator, &notify->iface);
    }
    if (notify) notify->iface.lpVtbl->Release(&notify->iface);
    if (enumerator) IMMDeviceEnumerator_Release(enumerator);
    if (need_uninit) CoUninitialize();
    return 0;
}

static void hub_destroy(rp_hub *h) {
    InterlockedExchange(&h->stop, 1);
    SetEvent(h->stop_event);
    if (h->thread) {
        WaitForSingleObject(h->thread, INFINITE);
        CloseHandle(h->thread);
    }
    if (h->stop_event) CloseHandle(h->stop_event);
    if (h->wake_event) CloseHandle(h->wake_event);
    if (h->device_event) CloseHandle(h->device_event);
    if (h->audio_event) CloseHandle(h->audio_event);
    DeleteCriticalSection(&h->list_lock);
    free(h);
}

void rp_close(rp_hub *h) {
    if (!h) return;
    EnterCriticalSection(&h->list_lock);
    int left = --h->refs;
    LeaveCriticalSection(&h->list_lock);
    if (left == 0) hub_destroy(h);
}

rp_hub *rp_open(void) {
    rp_hub *h = calloc(1, sizeof(*h));
    if (!h) return NULL;
    InitializeCriticalSection(&h->list_lock);
    h->refs = 1;
    h->stop_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    h->wake_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    h->device_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    h->audio_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!h->stop_event || !h->wake_event || !h->device_event || !h->audio_event) goto fail;

    h->thread = CreateThread(NULL, 0, sound_thread, h, 0, NULL);
    if (!h->thread) goto fail;
    return h;

fail:
    hub_destroy(h);
    return NULL;
}

int32_t rp_ready(rp_hub *h) {
    if (!h) return 0;
    return InterlockedCompareExchange(&h->ready, 0, 0) ? 1 : 0;
}

rp_listener *rp_listen(rp_hub *h) {
    if (!h) return NULL;
    HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!ev) return NULL;
    rp_listener *l = calloc(1, sizeof(*l));
    if (!l) {
        CloseHandle(ev);
        return NULL;
    }
    l->hub = h;
    l->event = ev;
    InitializeCriticalSection(&l->lock);

    EnterCriticalSection(&h->list_lock);
    if (h->listener_count >= RP_MAX_LISTENERS) {
        LeaveCriticalSection(&h->list_lock);
        DeleteCriticalSection(&l->lock);
        CloseHandle(ev);
        free(l);
        return NULL;
    }
    h->listeners[h->listener_count++] = l;
    h->refs++;
    LeaveCriticalSection(&h->list_lock);

    SetEvent(h->wake_event);
    return l;
}

void rp_listener_close(rp_listener *l) {
    if (!l) return;
    rp_hub *h = l->hub;
    InterlockedExchange(&l->stop, 1);
    SetEvent(l->event);
    EnterCriticalSection(&h->list_lock);
    for (size_t i = 0; i < h->listener_count; i++) {
        if (h->listeners[i] == l) {
            h->listeners[i] = h->listeners[h->listener_count - 1];
            h->listeners[h->listener_count - 1] = NULL;
            h->listener_count--;
            break;
        }
    }
    LeaveCriticalSection(&h->list_lock);

    SetEvent(h->wake_event);
    DeleteCriticalSection(&l->lock);
    CloseHandle(l->event);
    free(l);
    rp_close(h);
}

/* Windows cannot register a Win32 HANDLE in Blood's socket-only Poll; use rp_listener_wait instead. */
int32_t rp_listener_fd(rp_listener *l) { (void)l; return -1; }

int32_t rp_listener_wait(rp_listener *l, int32_t timeout_ms) {
    if (!l || InterlockedCompareExchange(&l->stop, 0, 0)) return -1;
    DWORD ms = timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms;
    DWORD r = WaitForSingleObject(l->event, ms);
    if (InterlockedCompareExchange(&l->stop, 0, 0)) return -1;
    return r == WAIT_OBJECT_0 ? 1 : 0;
}

void rp_listener_wake(rp_listener *l) {
    if (l && l->event) SetEvent(l->event);
}

uint64_t rp_listener_read(rp_listener *l, uint8_t *out, size_t cap, int32_t *closed) {
    if (closed) *closed = 0;
    if (!l) return 0;

    EnterCriticalSection(&l->lock);
    size_t want = cap - (cap % RP_FRAME_BYTES);
    size_t take = l->len < want ? l->len : want;
    take -= take % RP_FRAME_BYTES;
    if (take > 0) {
        size_t first = RP_RING_BYTES - l->head;
        if (first > take) first = take;
        memcpy(out, l->ring + l->head, first);
        if (take > first) memcpy(out + first, l->ring, take - first);
        l->head = (l->head + take) % RP_RING_BYTES;
        l->len -= take;
    }
    int emit_close = 0;
    if (l->len == 0 && l->pending_close) {
        emit_close = 1;
        l->pending_close = 0;
    }
    if (l->len >= RP_FRAME_BYTES || l->pending_close) {
        l->signaled = 1;
        SetEvent(l->event);
    } else {
        l->signaled = 0;
    }
    LeaveCriticalSection(&l->lock);

    if (closed) *closed = emit_close;
    return (uint64_t)take;
}
