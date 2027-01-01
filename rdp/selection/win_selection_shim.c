/* Watches and owns the Windows clipboard using a hidden message-only window in its own thread.
 *
 * Uses AddClipboardFormatListener so nothing is polled. Supports CF_UNICODETEXT (LF locally,
 * CRLF on the clipboard), PNG and CF_DIB/CF_DIBV5 pictures (DIB <-> PNG conversion happens in
 * Blood via rdp.png_of_dib / rdp.dib_of_png), and delayed rendering for rx_promise.
 * No global state is kept. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { TEXT = 0, PICTURE = 1, FILES = 2, PICTURE_DIB = 3, KINDS = 3 };
enum { WM_RX_CMD = WM_APP + 1 };
enum { CMD_NONE = 0, CMD_SET = 1, CMD_PROMISE = 2, CMD_REFUSE = 3 };
/* Upper bound for a blocked WM_RENDERFORMAT so a silent peer never hangs another app. */
enum { RENDER_TIMEOUT_MS = 10000 };

typedef struct rx_bytes {
    uint8_t *data;
    size_t len;
} rx_bytes;

typedef struct rx_selection {
    CRITICAL_SECTION lock;
    HANDLE event;        /* signaled for Blood waiter when clipboard data or wanted changes */
    HANDLE ready_event;  /* signaled once the message window is created */
    HANDLE render_event; /* signaled when rx_set/rx_refuse/rx_close answers WM_RENDERFORMAT */
    HANDLE thread;
    HWND hwnd;
    DWORD thread_id;
    wchar_t class_name[64];

    volatile LONG stop;
    int open_ok;
    size_t limits[KINDS];

    UINT cf_png;
    UINT cf_png_mime;

    /* Ownership and outgoing data (protected by `lock`). */
    int owning;
    int promised;
    int wanted;
    int in_render;
    int render_state; /* 0 = waiting, 1 = have data, 2 = refused */
    int cmd;
    int out_kind;
    rx_bytes out;     /* UTF-8 text or PNG bytes */
    rx_bytes out_dib; /* CF_DIB bytes for pictures */

    /* Incoming data waiting for Blood's rx_poll/rx_copy (protected by `lock`). */
    int has_ready;
    int ready_kind;
    rx_bytes ready;
} rx_selection;

static void free_bytes(rx_bytes *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
}

static int copy_bytes(rx_bytes *dst, const uint8_t *src, size_t len) {
    uint8_t *buf = NULL;
    if (len > 0) {
        buf = malloc(len);
        if (!buf) return 0;
        memcpy(buf, src, len);
    }
    free(dst->data);
    dst->data = buf;
    dst->len = len;
    return 1;
}

/* Other programs, such as the history of Windows, look at each new content for a moment. */
static int open_clipboard_retry(HWND hwnd) {
    for (int i = 0; i < 20; i++) {
        if (OpenClipboard(hwnd)) return 1;
        Sleep(10);
    }
    return 0;
}

static HGLOBAL global_copy(const void *src, size_t len) {
    if (len == 0) return NULL;
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, len);
    if (!h) return NULL;
    void *dst = GlobalLock(h);
    if (!dst) {
        GlobalFree(h);
        return NULL;
    }
    memcpy(dst, src, len);
    GlobalUnlock(h);
    return h;
}

/* Converts UTF-8 (with LF) to NUL-terminated UTF-16LE (with CRLF) for CF_UNICODETEXT. */
static HGLOBAL utf8_to_utf16_crlf(const uint8_t *src, size_t len) {
    int wide_len = MultiByteToWideChar(CP_UTF8, 0, (const char *)src, (int)len, NULL, 0);
    if (len > 0 && wide_len <= 0) return NULL;
    size_t cap = (size_t)wide_len;
    wchar_t *tmp = NULL;
    if (cap > 0) {
        tmp = malloc(cap * sizeof(wchar_t));
        if (!tmp) return NULL;
        if (MultiByteToWideChar(CP_UTF8, 0, (const char *)src, (int)len, tmp, wide_len) <= 0) {
            free(tmp);
            return NULL;
        }
    }
    size_t extra = 0;
    for (size_t i = 0; i < cap; i++) {
        if (tmp[i] == L'\n' && (i == 0 || tmp[i - 1] != L'\r')) extra++;
    }
    size_t total = cap + extra + 1u;
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, total * sizeof(wchar_t));
    if (!h) {
        free(tmp);
        return NULL;
    }
    wchar_t *dst = (wchar_t *)GlobalLock(h);
    if (!dst) {
        GlobalFree(h);
        free(tmp);
        return NULL;
    }
    size_t at = 0;
    for (size_t i = 0; i < cap; i++) {
        if (tmp[i] == L'\n' && (i == 0 || tmp[i - 1] != L'\r')) dst[at++] = L'\r';
        dst[at++] = tmp[i];
    }
    dst[at] = 0;
    GlobalUnlock(h);
    free(tmp);
    return h;
}

/* Converts NUL-terminated UTF-16LE (with CRLF) to UTF-8 (with LF). */
static int utf16_crlf_to_utf8(const wchar_t *src, size_t wchars, size_t limit, rx_bytes *out) {
    size_t len = 0;
    while (len < wchars && src[len] != 0) len++;
    wchar_t *norm = NULL;
    size_t nlen = 0;
    if (len > 0) {
        norm = malloc(len * sizeof(wchar_t));
        if (!norm) return 0;
        for (size_t i = 0; i < len; i++) {
            if (src[i] == L'\r' && i + 1 < len && src[i + 1] == L'\n') continue;
            norm[nlen++] = src[i];
        }
    }
    if (nlen == 0) {
        free(norm);
        return copy_bytes(out, NULL, 0);
    }
    int need = WideCharToMultiByte(CP_UTF8, 0, norm, (int)nlen, NULL, 0, NULL, NULL);
    if (need <= 0 || (size_t)need > limit) {
        free(norm);
        return 0;
    }
    uint8_t *buf = malloc((size_t)need);
    if (!buf) {
        free(norm);
        return 0;
    }
    int got = WideCharToMultiByte(CP_UTF8, 0, norm, (int)nlen, (char *)buf, need, NULL, NULL);
    free(norm);
    if (got <= 0) {
        free(buf);
        return 0;
    }
    free(out->data);
    out->data = buf;
    out->len = (size_t)got;
    return 1;
}

static void publish_ready(rx_selection *s, int kind, rx_bytes data) {
    EnterCriticalSection(&s->lock);
    free_bytes(&s->ready);
    s->ready = data;
    s->ready_kind = kind;
    s->has_ready = 1;
    LeaveCriticalSection(&s->lock);
    SetEvent(s->event);
}

static int read_raw_format(UINT fmt, size_t limit, rx_bytes *out) {
    HANDLE h = GetClipboardData(fmt);
    if (!h) return 0;
    SIZE_T size = GlobalSize(h);
    if (size == 0 || size > limit) return 0;
    const void *p = GlobalLock(h);
    if (!p) return 0;
    int ok = copy_bytes(out, (const uint8_t *)p, (size_t)size);
    GlobalUnlock(h);
    return ok;
}

static void read_clipboard(rx_selection *s) {
    if (GetClipboardOwner() == s->hwnd) return;
    if (!open_clipboard_retry(s->hwnd)) return;

    rx_bytes got = {NULL, 0};
    int kind = -1;

    if (IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        HANDLE h = GetClipboardData(CF_UNICODETEXT);
        if (h) {
            SIZE_T bytes = GlobalSize(h);
            const wchar_t *w = (const wchar_t *)GlobalLock(h);
            if (w && bytes >= sizeof(wchar_t)) {
                size_t wchars = (size_t)(bytes / sizeof(wchar_t));
                if (utf16_crlf_to_utf8(w, wchars, s->limits[TEXT], &got)) kind = TEXT;
            }
            if (w) GlobalUnlock(h);
        }
    } else if (s->cf_png && IsClipboardFormatAvailable(s->cf_png)) {
        if (read_raw_format(s->cf_png, s->limits[PICTURE], &got)) kind = PICTURE;
    } else if (s->cf_png_mime && IsClipboardFormatAvailable(s->cf_png_mime)) {
        if (read_raw_format(s->cf_png_mime, s->limits[PICTURE], &got)) kind = PICTURE;
    } else if (IsClipboardFormatAvailable(CF_DIBV5)) {
        if (read_raw_format(CF_DIBV5, s->limits[PICTURE], &got)) kind = PICTURE_DIB;
    } else if (IsClipboardFormatAvailable(CF_DIB)) {
        if (read_raw_format(CF_DIB, s->limits[PICTURE], &got)) kind = PICTURE_DIB;
    }

    CloseClipboard();
    if (kind >= 0) publish_ready(s, kind, got);
    else free_bytes(&got);
}

static void apply_command(rx_selection *s) {
    int cmd = CMD_NONE;
    int kind = TEXT;
    rx_bytes data = {NULL, 0};
    rx_bytes dib = {NULL, 0};

    EnterCriticalSection(&s->lock);
    cmd = s->cmd;
    s->cmd = CMD_NONE;
    kind = s->out_kind;
    if (cmd == CMD_SET) {
        copy_bytes(&data, s->out.data, s->out.len);
        copy_bytes(&dib, s->out_dib.data, s->out_dib.len);
    }
    LeaveCriticalSection(&s->lock);

    if (cmd == CMD_SET) {
        if (!open_clipboard_retry(s->hwnd)) goto done;
        EmptyClipboard();
        if (kind == TEXT) {
            HGLOBAL h = utf8_to_utf16_crlf(data.data ? data.data : (const uint8_t *)"", data.len);
            if (h && !SetClipboardData(CF_UNICODETEXT, h)) GlobalFree(h);
        } else if (kind == PICTURE) {
            if (s->cf_png && data.len > 0) {
                HGLOBAL h = global_copy(data.data, data.len);
                if (h && !SetClipboardData(s->cf_png, h)) GlobalFree(h);
            }
            if (dib.len > 0) {
                HGLOBAL h = global_copy(dib.data, dib.len);
                if (h && !SetClipboardData(CF_DIB, h)) GlobalFree(h);
            }
        }
        EnterCriticalSection(&s->lock);
        s->owning = 1;
        s->promised = 0;
        LeaveCriticalSection(&s->lock);
        CloseClipboard();
    } else if (cmd == CMD_PROMISE) {
        if (!open_clipboard_retry(s->hwnd)) goto done;
        EmptyClipboard();
        if (s->cf_png) SetClipboardData(s->cf_png, NULL);
        SetClipboardData(CF_DIB, NULL);
        EnterCriticalSection(&s->lock);
        s->owning = 1;
        s->promised = 1;
        s->render_state = 0;
        LeaveCriticalSection(&s->lock);
        CloseClipboard();
    }

done:
    free_bytes(&data);
    free_bytes(&dib);
}

static void render_format(rx_selection *s, UINT fmt) {
    int wait_needed = 0;
    EnterCriticalSection(&s->lock);
    if (!s->owning || (fmt != s->cf_png && fmt != CF_DIB)) {
        LeaveCriticalSection(&s->lock);
        return;
    }
    if (s->promised && s->render_state == 0 && !InterlockedCompareExchange(&s->stop, 0, 0)) {
        s->wanted = 1;
        s->in_render = 1;
        ResetEvent(s->render_event);
        wait_needed = 1;
    }
    LeaveCriticalSection(&s->lock);

    if (wait_needed) {
        SetEvent(s->event);
        WaitForSingleObject(s->render_event, RENDER_TIMEOUT_MS);
    }

    HGLOBAL h = NULL;
    EnterCriticalSection(&s->lock);
    s->in_render = 0;
    if (s->render_state == 1 || !s->promised) {
        const rx_bytes *src = fmt == s->cf_png ? &s->out : &s->out_dib;
        if (src->data && src->len > 0) h = global_copy(src->data, src->len);
    }
    LeaveCriticalSection(&s->lock);

    if (h && !SetClipboardData(fmt, h)) GlobalFree(h);
}

static LRESULT CALLBACK clip_wndproc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    rx_selection *s = (rx_selection *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    switch (msg) {
    case WM_NCCREATE: {
        CREATESTRUCTW *cs = (CREATESTRUCTW *)lparam;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
        return TRUE;
    }
    case WM_CLIPBOARDUPDATE:
        if (s) read_clipboard(s);
        return 0;
    case WM_RX_CMD:
        if (s) apply_command(s);
        return 0;
    case WM_RENDERFORMAT:
        if (s) render_format(s, (UINT)wparam);
        return 0;
    case WM_RENDERALLFORMATS:
        if (s && open_clipboard_retry(hwnd)) {
            EnterCriticalSection(&s->lock);
            int ready = s->owning && GetClipboardOwner() == hwnd && (s->render_state == 1 || !s->promised);
            rx_bytes png = {NULL, 0}, dib = {NULL, 0};
            if (ready && s->out_kind == PICTURE) {
                copy_bytes(&png, s->out.data, s->out.len);
                copy_bytes(&dib, s->out_dib.data, s->out_dib.len);
            }
            LeaveCriticalSection(&s->lock);
            if (s->cf_png && png.len > 0) {
                HGLOBAL h = global_copy(png.data, png.len);
                if (h && !SetClipboardData(s->cf_png, h)) GlobalFree(h);
            }
            if (dib.len > 0) {
                HGLOBAL h = global_copy(dib.data, dib.len);
                if (h && !SetClipboardData(CF_DIB, h)) GlobalFree(h);
            }
            free_bytes(&png);
            free_bytes(&dib);
            CloseClipboard();
        }
        return 0;
    case WM_DESTROYCLIPBOARD:
        if (s) {
            EnterCriticalSection(&s->lock);
            s->owning = 0;
            s->promised = 0;
            s->render_state = 2;
            LeaveCriticalSection(&s->lock);
            SetEvent(s->render_event);
        }
        return 0;
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        RemoveClipboardFormatListener(hwnd);
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }
}

static DWORD WINAPI clip_thread(LPVOID param) {
    rx_selection *s = (rx_selection *)param;
    HINSTANCE inst = GetModuleHandleW(NULL);
    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = clip_wndproc;
    wc.hInstance = inst;
    wc.lpszClassName = s->class_name;
    if (!RegisterClassExW(&wc)) {
        SetEvent(s->ready_event);
        return 1;
    }

    HWND hwnd = CreateWindowExW(0, s->class_name, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, inst, s);
    if (!hwnd || !AddClipboardFormatListener(hwnd)) {
        if (hwnd) DestroyWindow(hwnd);
        UnregisterClassW(s->class_name, inst);
        SetEvent(s->ready_event);
        return 1;
    }

    s->hwnd = hwnd;
    s->thread_id = GetCurrentThreadId();
    s->open_ok = 1;
    SetEvent(s->ready_event);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    s->hwnd = NULL;
    UnregisterClassW(s->class_name, inst);
    return 0;
}

rx_selection *rx_open(const uint8_t *name, size_t n, const uint8_t *cookie, size_t cookies,
                      uint64_t text_limit, uint64_t picture_limit, uint64_t files_limit) {
    (void)name; (void)n; (void)cookie; (void)cookies;
    if (text_limit == 0 || picture_limit == 0 || files_limit == 0) return NULL;

    rx_selection *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    InitializeCriticalSection(&s->lock);
    s->limits[TEXT] = (size_t)text_limit;
    s->limits[PICTURE] = (size_t)picture_limit;
    s->limits[FILES] = (size_t)files_limit;
    s->cf_png = RegisterClipboardFormatW(L"PNG");
    s->cf_png_mime = RegisterClipboardFormatW(L"image/png");
    swprintf(s->class_name, sizeof(s->class_name) / sizeof(s->class_name[0]),
             L"blood_rdp_clip_%p", (void *)s);

    s->event = CreateEventW(NULL, FALSE, FALSE, NULL);
    s->ready_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    s->render_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!s->event || !s->ready_event || !s->render_event) goto fail;

    s->thread = CreateThread(NULL, 0, clip_thread, s, 0, NULL);
    if (!s->thread) goto fail;
    WaitForSingleObject(s->ready_event, INFINITE);
    if (!s->open_ok) goto fail;
    return s;

fail:
    if (s->thread) {
        WaitForSingleObject(s->thread, INFINITE);
        CloseHandle(s->thread);
    }
    if (s->event) CloseHandle(s->event);
    if (s->ready_event) CloseHandle(s->ready_event);
    if (s->render_event) CloseHandle(s->render_event);
    DeleteCriticalSection(&s->lock);
    free(s);
    return NULL;
}

/* Reads what is there already, as after a change. */
void rx_look(rx_selection *s) { PostMessageW(s->hwnd, WM_CLIPBOARDUPDATE, 0, 0); }

void rx_close(rx_selection *s) {
    if (!s) return;
    InterlockedExchange(&s->stop, 1);
    EnterCriticalSection(&s->lock);
    s->render_state = 2;
    LeaveCriticalSection(&s->lock);
    SetEvent(s->render_event);
    SetEvent(s->event);
    if (s->hwnd) PostMessageW(s->hwnd, WM_CLOSE, 0, 0);
    if (s->thread) {
        WaitForSingleObject(s->thread, INFINITE);
        CloseHandle(s->thread);
    }
    free_bytes(&s->out);
    free_bytes(&s->out_dib);
    free_bytes(&s->ready);
    if (s->event) CloseHandle(s->event);
    if (s->ready_event) CloseHandle(s->ready_event);
    if (s->render_event) CloseHandle(s->render_event);
    DeleteCriticalSection(&s->lock);
    free(s);
}

/* Windows cannot register a Win32 HANDLE in Blood's socket-only Poll; use rx_wait instead. */
int32_t rx_fd(rx_selection *s) { (void)s; return -1; }

int32_t rx_wait(rx_selection *s, int32_t timeout_ms) {
    if (!s || InterlockedCompareExchange(&s->stop, 0, 0)) return -1;
    DWORD ms = timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms;
    DWORD r = WaitForSingleObject(s->event, ms);
    if (InterlockedCompareExchange(&s->stop, 0, 0)) return -1;
    return r == WAIT_OBJECT_0 ? 1 : 0;
}

void rx_wake(rx_selection *s) {
    if (s && s->event) SetEvent(s->event);
}

int64_t rx_poll(rx_selection *s) {
    if (!s) return -1;
    EnterCriticalSection(&s->lock);
    int64_t result = s->has_ready ? (int64_t)s->ready.len : -1;
    LeaveCriticalSection(&s->lock);
    return result;
}

uint32_t rx_kind(rx_selection *s) {
    if (!s) return TEXT;
    EnterCriticalSection(&s->lock);
    uint32_t kind = s->has_ready ? (uint32_t)s->ready_kind : TEXT;
    LeaveCriticalSection(&s->lock);
    return kind;
}

uint64_t rx_copy(rx_selection *s, uint8_t *out, size_t cap) {
    if (!s) return 0;
    EnterCriticalSection(&s->lock);
    if (!s->has_ready) {
        LeaveCriticalSection(&s->lock);
        return 0;
    }
    size_t n = s->ready.len < cap ? s->ready.len : cap;
    if (n > 0) memcpy(out, s->ready.data, n);
    free_bytes(&s->ready);
    s->has_ready = 0;
    LeaveCriticalSection(&s->lock);
    return (uint64_t)n;
}

void rx_set(rx_selection *s, uint32_t kind, const uint8_t *data, size_t n, const uint8_t *more, size_t m) {
    if (!s || kind >= KINDS || n > s->limits[kind] || m > s->limits[PICTURE]) return;
    int fulfill_promise = 0;
    int wake_render = 0;
    EnterCriticalSection(&s->lock);
    copy_bytes(&s->out, data, n);
    copy_bytes(&s->out_dib, kind == PICTURE ? more : NULL, kind == PICTURE ? m : 0);
    s->out_kind = (int)kind;
    if (s->owning && s->promised && kind == PICTURE) {
        s->promised = 0;
        s->render_state = 1;
        fulfill_promise = 1;
    } else {
        wake_render = s->in_render;
        s->render_state = wake_render ? 2 : 0;
        s->cmd = CMD_SET;
    }
    LeaveCriticalSection(&s->lock);
    if (fulfill_promise) {
        SetEvent(s->render_event);
    } else {
        if (wake_render) SetEvent(s->render_event);
        if (s->hwnd) PostMessageW(s->hwnd, WM_RX_CMD, 0, 0);
    }
}

void rx_promise(rx_selection *s) {
    if (!s) return;
    EnterCriticalSection(&s->lock);
    free_bytes(&s->out);
    free_bytes(&s->out_dib);
    s->out_kind = PICTURE;
    s->render_state = 0;
    s->cmd = CMD_PROMISE;
    LeaveCriticalSection(&s->lock);
    SetEvent(s->render_event);
    if (s->hwnd) PostMessageW(s->hwnd, WM_RX_CMD, 0, 0);
}

int32_t rx_is_wanted(rx_selection *s) {
    if (!s) return 0;
    EnterCriticalSection(&s->lock);
    int32_t wanted = s->wanted;
    s->wanted = 0;
    LeaveCriticalSection(&s->lock);
    return wanted;
}

void rx_refuse(rx_selection *s) {
    if (!s) return;
    EnterCriticalSection(&s->lock);
    s->promised = 0;
    s->wanted = 0;
    s->render_state = 2;
    LeaveCriticalSection(&s->lock);
    SetEvent(s->render_event);
}
