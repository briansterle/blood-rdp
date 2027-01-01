/* The room on a disk, which Blood's library cannot tell. */
#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#include <stdlib.h>
#include <windows.h>

int32_t rd_room(int32_t folder, uint64_t *total, uint64_t *left) {
    (void)folder; (void)total; (void)left;
    return -1;
}

int32_t rd_room_path(const uint8_t *path, size_t len, uint64_t *total, uint64_t *left) {
    if (!path || len == 0 || len > 32767) return -1;
    int need = MultiByteToWideChar(CP_UTF8, 0, (const char *)path, (int)len, NULL, 0);
    if (need <= 0) return -1;
    wchar_t *wide = malloc(((size_t)need + 1) * sizeof *wide);
    if (!wide) return -1;
    int written = MultiByteToWideChar(CP_UTF8, 0, (const char *)path, (int)len, wide, need);
    if (written <= 0) { free(wide); return -1; }
    wide[written] = 0;
    ULARGE_INTEGER avail, all, ignored;
    BOOL ok = GetDiskFreeSpaceExW(wide, &avail, &all, &ignored);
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
#endif
