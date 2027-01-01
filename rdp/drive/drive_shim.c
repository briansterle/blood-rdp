/* The room on a disk, which Blood's library cannot tell. */
#include <stdint.h>
#include <sys/statvfs.h>

int32_t rd_room(int32_t folder, uint64_t *total, uint64_t *left) {
    struct statvfs disk;
    if (fstatvfs(folder, &disk) != 0) return -1;
    *total = (uint64_t)disk.f_blocks * disk.f_frsize;
    *left = (uint64_t)disk.f_bavail * disk.f_frsize;
    return 0;
}
