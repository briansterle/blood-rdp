/* Stands in for bus_shim.c where desktops do not use D-Bus: connecting always fails. */
#include <stddef.h>
#include <stdint.h>

int32_t rb_connect(const uint8_t *path, size_t n) { (void)path; (void)n; return -1; }
void rb_close(int32_t fd) { (void)fd; }
int32_t rb_send(int32_t fd, const uint8_t *data, size_t n) { (void)fd; (void)data; (void)n; return -1; }
int64_t rb_receive(int32_t fd, uint8_t *out, size_t n, int32_t *files, size_t most, uint32_t *count, size_t counts) {
    (void)fd; (void)out; (void)n; (void)files; (void)most; (void)count; (void)counts;
    return -1;
}
int32_t rb_wait(int32_t fd, int32_t ms) { (void)fd; (void)ms; return 0; }
int32_t rb_group(void) { return -1; }
int32_t rb_join(int32_t group, int32_t fd, int32_t to_write) { (void)group; (void)fd; (void)to_write; return -1; }
int32_t rb_prepare(int32_t fd) { (void)fd; return -1; }
int64_t rb_read(int32_t fd, uint8_t *out, size_t n) { (void)fd; (void)out; (void)n; return -1; }
int64_t rb_write(int32_t fd, const uint8_t *data, size_t n) { (void)fd; (void)data; (void)n; return -1; }
