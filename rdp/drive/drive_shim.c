/* What Blood's library lacks: the room on a disk, and on Windows also new names and times for files. */
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

#if defined(_WIN32)
#include <stdlib.h>
#include <string.h>
#include <windows.h>

int32_t rd_room(int32_t folder, uint64_t *total, uint64_t *left) {
    (void)folder; (void)total; (void)left;
    return -1;
}

static wchar_t *widen(const uint8_t *text, size_t len) {
    int need = len > 0 && len <= 32767 ? MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)text, (int)len, NULL, 0) : 0;
    wchar_t *wide = need > 0 ? calloc((size_t)need + 1, sizeof *wide) : NULL;
    if (wide) MultiByteToWideChar(CP_UTF8, 0, (const char *)text, (int)len, wide, need);
    return wide;
}

/* The full path of `name` in `folder`, in the form that Windows takes literally and at any length. */
static wchar_t *locate(const uint8_t *folder, size_t n, const uint8_t *name, size_t m) {
    static const wchar_t literal[] = L"\\\\?\\", share[] = L"\\\\?\\UNC\\";
    wchar_t *given = widen(folder, n), *rest = m > 0 ? widen(name, m) : calloc(1, sizeof *rest), *out = NULL;
    DWORD size = given && rest ? GetFullPathNameW(given, 0, NULL, NULL) : 0;
    wchar_t *full = size > 0 ? calloc(size, sizeof *full) : NULL;
    if (full && GetFullPathNameW(given, size, full, NULL) < size) {
        const wchar_t *start = L"", *at = full;
        if (full[0] != L'\\' || full[1] != L'\\') start = literal;
        else if (full[2] != L'?' && full[2] != L'.') { start = share; at = full + 2; }
        size_t length = wcslen(at);
        while (length > 0 && at[length - 1] == L'\\') length--;
        size_t before = wcslen(start), after = wcslen(rest);
        out = calloc(before + length + after + 2, sizeof *out);
        if (out) {
            memcpy(out, start, before * sizeof *out);
            memcpy(out + before, at, length * sizeof *out);
            out[before + length] = L'\\';
            memcpy(out + before + length + 1, rest, after * sizeof *out);
        }
    }
    free(given);
    free(rest);
    free(full);
    return out;
}

/* 0, or what `done_on_windows` makes of it. */
static int32_t outcome(BOOL done) {
    if (done) return 0;
    switch (GetLastError()) {
    case ERROR_ACCESS_DENIED:
    case ERROR_SHARING_VIOLATION: return 1;
    case ERROR_ALREADY_EXISTS:
    case ERROR_FILE_EXISTS: return 2;
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND: return 3;
    default: return 4;
    }
}

int32_t rd_rename(const uint8_t *folder, size_t n, const uint8_t *from, size_t f, const uint8_t *to, size_t t, bool replace) {
    wchar_t *old = locate(folder, n, from, f), *new = locate(folder, n, to, t);
    int32_t result = old && new ? outcome(MoveFileExW(old, new, replace ? MOVEFILE_REPLACE_EXISTING : 0)) : 4;
    free(old);
    free(new);
    return result;
}

/* Times in 100 ns since 1601, or 0 to leave one as it is. */
int32_t rd_set_times(const uint8_t *folder, size_t n, const uint8_t *name, size_t m, uint64_t accessed, uint64_t written) {
    wchar_t *path = locate(folder, n, name, m);
    if (!path) return 4;
    HANDLE file = CreateFileW(path, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                              OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    free(path);
    if (file == INVALID_HANDLE_VALUE) return outcome(FALSE);
    FILETIME a = {(DWORD)accessed, (DWORD)(accessed >> 32)}, w = {(DWORD)written, (DWORD)(written >> 32)};
    int32_t result = outcome(SetFileTime(file, NULL, accessed ? &a : NULL, written ? &w : NULL));
    CloseHandle(file);
    return result;
}

int32_t rd_room_path(const uint8_t *path, size_t len, uint64_t *total, uint64_t *left) {
    wchar_t *wide = widen(path, len);
    ULARGE_INTEGER avail, all;
    BOOL ok = wide && GetDiskFreeSpaceExW(wide, &avail, &all, NULL);
    free(wide);
    if (!ok) return -1;
    *total = all.QuadPart;
    *left = avail.QuadPart;
    return 0;
}
#else
#include <sys/statvfs.h>

int32_t rd_room(int32_t folder, uint64_t *total, uint64_t *left) {
    struct statvfs disk;
    if (fstatvfs(folder, &disk) != 0) return -1;
    *total = (uint64_t)disk.f_blocks * disk.f_frsize;
    *left = (uint64_t)disk.f_bavail * disk.f_frsize;
    return 0;
}

int32_t rd_room_path(const uint8_t *path, size_t len, uint64_t *total, uint64_t *left) {
    (void)path; (void)len; (void)total; (void)left;
    return -1;
}

int32_t rd_rename(const uint8_t *folder, size_t n, const uint8_t *from, size_t f, const uint8_t *to, size_t t, bool replace) {
    (void)folder; (void)n; (void)from; (void)f; (void)to; (void)t; (void)replace;
    return 4;
}

int32_t rd_set_times(const uint8_t *folder, size_t n, const uint8_t *name, size_t m, uint64_t accessed, uint64_t written) {
    (void)folder; (void)n; (void)name; (void)m; (void)accessed; (void)written;
    return 4;
}
#endif
