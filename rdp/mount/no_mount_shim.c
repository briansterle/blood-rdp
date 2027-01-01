/* Stands in for mount_shim.c where there is no FUSE: opening always fails. */
#include <stddef.h>
#include <stdint.h>

void *rm_open(void) { return NULL; }
void *rm_open_shares(void) { return NULL; }
void rm_close(void *m) { (void)m; }
int32_t rm_fd(void *m) { (void)m; return -1; }
uint64_t rm_folder(void *m, uint8_t *out, size_t cap) { (void)m; (void)out; (void)cap; return 0; }
uint64_t rm_read(void *m, uint8_t *out, size_t cap) { (void)m; (void)out; (void)cap; return 0; }
void rm_write(void *m, const uint8_t *data, size_t n) { (void)m; (void)data; (void)n; }
